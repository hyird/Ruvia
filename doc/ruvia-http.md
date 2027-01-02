# `ruvia-http` 协议层 API 手册

`ruvia::http` 只解析字节、生成事件和写出计划。调用方负责 I/O、时钟和线程；异步驱动、TLS 和 QUIC 传输见 [Web 手册](ruvia-web.md)。

[按头文件查接口](#3-公开头索引)。点击各节标题查看完整声明；跨库规则见[公共契约](api-contract.md)。

## 目录

- [1. 定位与接入](#1-定位与接入)
- [2. 通用契约](#2-通用契约)
- [3. 公开头索引](#3-公开头索引)
- [4. 基础值与文本工具](#4-基础值与文本工具)
- [5. 首部与请求模型](#5-首部与请求模型)
- [6. 响应模型](#6-响应模型)
- [7. 内容编码、Multipart 与 SSE](#7-内容编码multipart-与-sse)
- [8. 目标、源站、转发与连接元数据](#8-目标源站转发与连接元数据)
- [9. 缓存、条件请求、范围、Cookie、CORS 与内容协商](#9-缓存条件请求范围cookiecors-与内容协商)
- [10. HTTP/1.x](#10-http1x)
- [11. HTTP/2 与多路复用共享词汇](#11-http2-与多路复用共享词汇)
- [12. HTTP/3 与 QUIC](#12-http3-与-quic)
- [13. WebSocket、Capsule 与 CONNECT-UDP](#13-websocketcapsule-与-connect-udp)
- [14. 编译期字符串原语](#14-编译期字符串原语)

## 1. 定位与接入

### 1.1 依赖与构建开关

链接静态库 `ruvia::http`。zlib、Brotli 和 Zstandard 仅供实现使用。HTTP/2 和 HTTP/3 可独立启用，分别引入 nghttp2 和 nghttp3 1.18.0+。关闭后不编译对应实现、不安装会话头，也不引入对应依赖。

用 `#if defined(RUVIA_ENABLE_HTTP2)` 或 `#if defined(RUVIA_ENABLE_HTTP3)` 判断可用性；`ruviaConfig.cmake` 导出同名变量。见[构建选项](README.md#21-cmake-选项与条件编译宏)。

### 1.2 最短接入

```cmake
find_package(ruvia REQUIRED COMPONENTS http)
target_link_libraries(my_proxy PRIVATE ruvia::http)
```

HTTP/1.1 服务端先[解析请求头](#api-http1-server-request-h)，再按计划[读取正文](#api-http1-message-body-h)、[写出响应](#api-http1-server-response-h)：

```cpp
#include "ruvia/http1_server_request.h"
#include "ruvia/http_io_buffer.h"

ruvia::http_io_buffer input;
ruvia::http1_server_request_parser parser;

// 驱动把 socket 读到的字节写入 input.prepare(n) 并 commit(n) 后：
auto step = parser.parse(input.view());  // 借用 input 当前可读字节
if (step.holds<ruvia::decode_need_input>()) {
    // 继续读；parser 记住已扫描偏移，下次以同一前缀加新字节调用
} else if (const auto* failure = step.get_if<ruvia::http1_server_request_parse_failure>()) {
    auto error = ruvia::make_http_protocol_error(failure->error());  // 映射为状态码与稳定机器码
} else {
    auto parsed = std::move(parser).take_parsed_request();          // 借用 input 中的字节
    // 依据 parsed.body_plan_ 构造正文解码器；头部字节为 step.consumed_bytes()，处理完成后 input.consume(...) 并 parser.reset()
}
```

## 2. 通用契约

### 2.1 借用与生命周期

- **留存视图**：先确认数据属于输入、调用方的 `storage`、解析器还是事件。所有者被修改、移动、重置或销毁后，重新获取视图。`borrowed_range` 只允许迭代器比视图活得久，不保活底层数据。
- **传入序列**：[`argument_list<T>`](#api-borrowed-text-h) 只借用到调用结束，元素引用的数据却可能被结果继续借用。返回首部视图时可传左值、临时借用范围或[借用型临时消息](#api-http-header-views-h)，不可传临时所有者。仅同步读取的 `const http_header_range_view&` 无此限制。
- **空指针**：`borrowed_text`、`http_header_view`、`http_forwarded_header_spec` 和 [`outbound_bytes`](#api-outbound-bytes-h) 将空 `const char*` 视为空文本。后者也接受空 `char*`，但拒绝字面量 `nullptr`。
- **提取结果**：借用内部存储和解码 HTTP/1 正文须用左值。[请求解析器](#api-http1-server-request-h) 的 `take_parsed_request() &&` 取走请求和两项计划，字段恢复默认值，解析器仍为 `finished`，只能重置或销毁。值、事件和计划的 `take_*()` 仅腾空相应字段，依赖该字段的操作仍受限制：[`take_host()`](#api-http-client-redirect-h) 后 `origin()` 抛 `std::invalid_argument`；[`take_subprotocol()`](#api-websocket-handshake-h) 后 `for_each_response_part()` 省略 `Sec-WebSocket-Protocol`。
- **流控**：[`http_received_data_credit`](#api-http-multiplexed-stream-h) 只可移动，析构时向签发连接归还对应字节数。

**回调**在触发操作或信用凭证析构的线程同步执行。单次 visitor 只借用到返回；连接留存的 `context` 须活到解绑或连接销毁。[HTTP/3 信用接收器](#api-http3-connection-h) 由引用计数账本持有，连接析构时自动解绑。

回调不得修改、重入、移动或销毁宿主。例外是 [HTTP/2 DATA 输出观察器](#api-http2-connection-h)，游标提交后可再次 `submit_*` 或 `drain_output_batch`。`noexcept` 观察器、信用和存储预算回调不得抛异常。[Capsule 回调](#api-http-capsule-h) 抛异常后，解码器进入 `failed`（`callback_failed`），须 `reset()`。

### 2.2 增量解析与消费字节

每次只丢弃 [`decode_step`](#api-decode-step-h) 的 `consumed_bytes()` 指定的前缀，保留其余字节。`need_input` 时解析器记住扫描偏移。进入终态后，提取型解析器再次解析会抛 `std::logic_error`，流式解码器则重放终态且不再消费字节。

| 输入入口 | 交付与消费 | 何时可重试 | 输入寿命 |
| --- | --- | --- | --- |
| HTTP/2 `feed()` | `events_pending` 消费零字节，其余状态消费整个输入 | 取尽待处理事件后重试未消费的输入 | 保持至该次的全部事件取出且派生视图失效 |
| HTTP/3 `read_stream()` | `events_pending` 不消费，`credit_bytes_` 只报告可立即归还的流控信用 | 取尽上次的事件再重试 | 借用模式下保持至该次事件取尽 |
| WebSocket `feed()` | 打开时接纳并复制输入。等待对端 EOF 时接纳并丢弃。背压时不追加 | 解析已缓冲输入再重试 | 输入可在调用返回后释放，事件视图另借用连接缓冲区 |

### 2.3 错误模型

输入不足、背压、排队和完成用状态表示。外部格式、配额或响应头错误通过返回值报告（`variant` 成功值在前）。[`make_http_protocol_error()`](#api-http-protocol-h) 将解析或解码错误映射为状态码和稳定机器码，不抛异常。

本地参数、配置或调用顺序错误抛 `std::invalid_argument` 或 `std::logic_error`。传入[受检整数](#api-checked-integer-h)前不要窄化。编解码库无法运行时抛 [`http_content_codec_error`](#api-http-content-codec-h)，分配失败原样传播 `std::bad_alloc`。

### 2.4 失败原子性

| 接口保证或失败状态 | 如何处理 |
| --- | --- |
| 失败保留原内容或窗口 | 包括分配失败。恢复资源后可用相同输入重试。 |
| HTTP/2、HTTP/3 连接或 `http_content_coding_stack_decoder` 置毒或致命失败 | 销毁，不可重置。 |
| `http_content_decoder`、`http_content_encoder` 抛 `std::bad_alloc` 或 `http_content_codec_error` | 进入 `failed`，复用前调用 `reset()`。 |
| `http_transfer_coding_stack_decoder` 或 `http_capsule_decoder` 置毒 | 复用前调用 `reset()`。 |

注明先提交后释放的对象在赋值、清空或重分配时，旧存储的 `release` 回调看到的是新状态。

## 3. 公开头索引

以 `"ruvia/<文件名>"` 包含。实际安装集合由 [`ruvia-http/src/sources.cmake`](../ruvia-http/src/sources.cmake) 的 `PUBLIC_HEADERS` 决定。

| 章节 | 头文件 | 安装条件 | 领域 |
| --- | --- | --- | --- |
| [4.1](#api-borrowed-text-h) | `ruvia/borrowed_text.h` | 无条件 | 防悬垂借用文本 / 连续序列视图 |
| [4.2](#api-checked-integer-h) | `ruvia/checked_integer.h` | 无条件 | 受检整数强类型机制与 `positive_size` |
| [4.3](#api-decimal-text-h) | `ruvia/decimal_text.h` | 无条件 | 十进制格式化、严格解析与饱和算术 |
| [4.4](#api-utf8-h) | `ruvia/utf8.h` | 无条件 | UTF-8 序列扫描与校验 |
| [4.5](#api-binary-text-encoding-h) | `ruvia/binary_text_encoding.h` | 无条件 | 十六进制与 Base64 编解码 |
| [4.6](#api-url-encoding-h) | `ruvia/url_encoding.h` | 无条件 | 百分号 / 表单编解码与 URI 路径比较 |
| [4.7](#api-ip-address-h) | `ruvia/ip_address.h` | 无条件 | IP 地址、端点、CIDR 与 `port_number` |
| [4.8](#api-decode-step-h) | `ruvia/decode_step.h` | 无条件 | 增量解析单步结果与处理器三态 |
| [4.9](#api-http-io-buffer-h) | `ruvia/http_io_buffer.h` | 无条件 | 流式读写缓冲 |
| [4.10](#api-http-protocol-h) | `ruvia/http_protocol.h` | 无条件 | 字节预算、流标识与结束标志、协议错误与解析错误枚举 |
| [4.11](#api-http-status-h) | `ruvia/http_status.h` | 无条件 | 状态码强类型、标准状态码常量与原因短语 |
| [4.12](#api-http-message-h) | `ruvia/http_message.h` | 无条件 | 协议版本、scheme、请求目标形式与方法分类 |
| [4.13](#api-http-content-length-h) | `ruvia/http_content_length.h` | 无条件 | 出站长度受检类型 |
| [4.14](#api-http-field-section-budget-h) | `ruvia/http_field_section_budget.h` | 无条件 | 字段区段字节与行数预算 |
| [4.15](#api-http-date-h) | `ruvia/http_date.h` | 无条件 | IMF-fixdate 与 RFC 3339 UTC 格式化与解析 |
| [4.16](#api-byte-view-h) | `ruvia/byte_view.h` | 无条件 | `std::byte` 只读/可写字节视图与防悬垂转换 |
| [4.17](#api-outbound-bytes-h) | `ruvia/outbound_bytes.h` | 无条件 | 出站字节拥有者与共享不可变字节区间 |
| [5.1](#api-http-field-syntax-h) | `ruvia/http_field_syntax.h` | 无条件 | RFC 9110 字段行词法、引号字符串、列表/参数扫描与 `Upgrade` |
| [5.2](#api-http-header-h) | `ruvia/http_header.h` | 无条件 | 核心首部值类型与连续单块容器 |
| [5.3](#api-http-header-views-h) | `ruvia/http_header_views.h` | 无条件 | 首部集合概念、类型擦除视图、查找与可变首部参数 |
| [5.4](#api-http-request-head-view-h) | `ruvia/http_request_head_view.h` | 无条件 | 跨协议出站请求头借用视图 |
| [5.5](#api-http-request-h) | `ruvia/http_request.h` | 无条件 | 服务端请求描述符与请求 Trailer |
| [5.6](#api-http-request-expectation-h) | `ruvia/http_request_expectation.h` | 无条件 | `Expect` / `100-continue` 状态 |
| [5.7](#api-http-request-content-plan-h) | `ruvia/http_request_content_plan.h` | 无条件 | 客户端请求内容计划 |
| [5.8](#api-http-request-body-failure-h) | `ruvia/http_request_body_failure.h` | 无条件 | 请求体失败分类与错误映射 |
| [5.9](#api-http-client-response-head-h) | `ruvia/http_client_response_head.h` | 无条件 | 客户端收到的响应头 |
| [6.1](#api-http-response-h) | `ruvia/http_response.h` | 无条件 | 最终响应模型、临时响应头与 HTTP/1.1 101 升级响应头 |
| [6.2](#api-http-response-headers-h) | `ruvia/http_response_headers.h` | 无条件 | 响应首部集合 |
| [6.3](#api-http-response-body-h) | `ruvia/http_response_body.h` | 无条件 | 响应正文表示（含不透明外部正文）与写出计划 |
| [6.4](#api-http-response-stream-h) | `ruvia/http_response_stream.h` | 无条件 | 流式响应提交计划 |
| [6.5](#api-http-response-head-error-h) | `ruvia/http_response_head_error.h` | 无条件 | 跨协议响应头提交与规划错误枚举 |
| [7.1](#api-http-content-coding-h) | `ruvia/http_content_coding.h` | 无条件 | coding 模型、编码栈与可压缩判定 |
| [7.2](#api-http-content-codec-h) | `ruvia/http_content_codec.h` | 无条件 | 内容编解码器、整段门面与多层流式解码器 |
| [7.3](#api-http-transfer-coding-h) | `ruvia/http_transfer_coding.h` | 无条件 | 传输编码栈增量解码 |
| [7.4](#api-http-multipart-h) | `ruvia/http_multipart.h` | 无条件 | `multipart/form-data` 解析 |
| [7.5](#api-http-server-sent-events-h) | `ruvia/http_server_sent_events.h` | 无条件 | SSE 格式化与增量解析 |
| [7.6](#api-http-codec-memory-h) | `ruvia/http_codec_memory.h` | 无条件 | 原生 codec 内存预算与分配回调 |
| [8.1](#api-http-authority-h) | `ruvia/http_authority.h` | 无条件 | authority 与源站视图 |
| [8.2](#api-http-target-origin-h) | `ruvia/http_target_origin.h` | 无条件 | RFC 9110 §7.4 目标源判定 |
| [8.3](#api-http-proxy-forwarding-h) | `ruvia/http_proxy_forwarding.h` | 无条件 | 代理目标规范化与转发字段 |
| [8.4](#api-http-client-ip-h) | `ruvia/http_client_ip.h` | 无条件 | 可信代理下的客户端 IP 提取 |
| [8.5](#api-proxy-protocol-h) | `ruvia/proxy_protocol.h` | 无条件 | HAProxy PROXY protocol v1 / v2 |
| [8.6](#api-http-client-redirect-h) | `ruvia/http_client_redirect.h` | 无条件 | 客户端重定向规划 |
| [8.7](#api-http-connection-advertisement-h) | `ruvia/http_connection_advertisement.h` | 无条件 | `ORIGIN` / `ALTSVC` 通告值 |
| [8.8](#api-http-priority-h) | `ruvia/http_priority.h` | 无条件 | RFC 9218 优先级 |
| [8.9](#api-http-uri-h) | `ruvia/http_uri.h` | 无条件 | DNS 原语与零拷贝 HTTP(S)/WS(S) URL 拆解 |
| [8.10](#api-http-alt-svc-h) | `ruvia/http_alt_svc.h` | 无条件 | RFC 7838 `Alt-Svc` 字段纯协议解析 |
| [9.1](#api-http-cache-h) | `ruvia/http_cache.h` | 无条件 | Cache-Control、Vary 与 304 首部 |
| [9.2](#api-http-representation-h) | `ruvia/http_representation.h` | 无条件 | 条件请求、ETag 与表示响应计划 |
| [9.3](#api-http-range-h) | `ruvia/http_range.h` | 无条件 | Range / Content-Range 与字节范围切片 |
| [9.4](#api-http-cookie-h) | `ruvia/http_cookie.h` | 无条件 | Cookie 属性、`Set-Cookie` 解析与写出 |
| [9.5](#api-http-cookie-jar-h) | `ruvia/http_cookie_jar.h` | 无条件 | 客户端 Cookie 容器 |
| [9.6](#api-http-cors-h) | `ruvia/http_cors.h` | 无条件 | CORS 策略原语 |
| [9.7](#api-http-content-negotiation-h) | `ruvia/http_content_negotiation.h` | 无条件 | Accept 匹配与响应编码协商 |
| [10.1](#api-http1-connection-plan-h) | `ruvia/http1_connection_plan.h` | 无条件 | HTTP/1 分帧值与连接复用计划 |
| [10.2](#api-http1-server-request-h) | `ruvia/http1_server_request.h` | 无条件 | 服务端请求头解析 |
| [10.3](#api-http1-message-body-h) | `ruvia/http1_message_body.h` | 无条件 | HTTP/1 消息正文解码 |
| [10.4](#api-http1-chunked-body-h) | `ruvia/http1_chunked_body.h` | 无条件 | chunked 分帧解码 |
| [10.5](#api-http1-server-response-h) | `ruvia/http1_server_response.h` | 无条件 | 服务端响应头计划与写出 |
| [10.6](#api-http1-client-request-h) | `ruvia/http1_client_request.h` | 无条件 | 客户端请求写出 |
| [10.7](#api-http1-client-response-h) | `ruvia/http1_client_response.h` | 无条件 | 客户端响应头解析 |
| [11.1](#api-http-multiplexed-stream-h) | `ruvia/http_multiplexed_stream.h` | 无条件 | HTTP/2 与 HTTP/3 共享事件、状态、H3 错误码（条件）与流控凭证 |
| [11.2](#api-http2-frame-h) | `ruvia/http2_frame.h` | `RUVIA_ENABLE_HTTP2` | HTTP/2 连接前言、帧头编解码与明文前言探测 |
| [11.3](#api-http2-push-h) | `ruvia/http2_push.h` | `RUVIA_ENABLE_HTTP2` | Server Push 承诺请求与事件 |
| [11.4](#api-http2-connection-h) | `ruvia/http2_connection.h` | `RUVIA_ENABLE_HTTP2` | HTTP/2 连接状态机（包含 `http2_observation.h`） |
| [11.5](#api-http2-observation-h) | `ruvia/http2_observation.h` | `RUVIA_ENABLE_HTTP2` | HTTP/2 帧与 HPACK 解码观察及指纹采集器 |
| [11.6](#api-http-observation-h) | `ruvia/http_observation.h` | 无条件 | HTTP/2 与 HTTP/3 共用的字段观察阶段、字段节类型与指纹预算 |
| [12.1](#api-http3-connection-h) | `ruvia/http3_connection.h` | `RUVIA_ENABLE_HTTP3` | HTTP/3 与 QPACK 状态机（包含 `http3_observation.h`） |
| [12.2](#api-quic-varint-h) | `ruvia/quic_varint.h` | 无条件 | RFC 9000 §16 QUIC 变长整数编解码 |
| [12.3](#api-http3-observation-h) | `ruvia/http3_observation.h` | `RUVIA_ENABLE_HTTP3` | HTTP/3 帧类型、QPACK 解码观察与指纹采集器 |
| [12.4](#api-quic-types-h) | `ruvia/quic_types.h` | `RUVIA_ENABLE_HTTP3` | QUIC 版本常量、时间戳、无状态重置令牌与 `quic_cid` |
| [13.1](#api-websocket-handshake-h) | `ruvia/websocket_handshake.h` | 无条件 | WebSocket HTTP/1.1 服务端握手（包含 `websocket_handshake_common.h`） |
| [13.2](#api-websocket-client-handshake-h) | `ruvia/websocket_client_handshake.h` | 无条件 | WebSocket 客户端握手 |
| [13.3](#api-websocket-protocol-h) | `ruvia/websocket_protocol.h` | 无条件 | WebSocket 连接帧状态机与 permessage-deflate（包含 `websocket_frame.h`） |
| [13.4](#api-http-capsule-h) | `ruvia/http_capsule.h` | 无条件 | Capsule 编解码与 HTTP Datagram 会话 |
| [13.5](#api-http-connect-udp-h) | `ruvia/http_connect_udp.h` | 无条件 | `CONNECT-UDP` 路径与请求校验 |
| [13.6](#api-websocket-frame-h) | `ruvia/websocket_frame.h` | 无条件 | RFC 6455 WebSocket 底层帧头编解码、关闭码、掩码与增量读帧 |
| [13.7](#api-websocket-handshake-common-h) | `ruvia/websocket_handshake_common.h` | 无条件 | HTTP/1.1 与 Extended CONNECT 共用的 WebSocket 服务端握手选项、错误与协商结果 |
| [14.1](#api-fixed-string-h) | `ruvia/fixed_string.h` | 无条件 | 编译期字符串字面量 NTTP |

## 4. 基础值与文本工具

本章各头不执行 I/O，均可在任何线程独立使用。除非另有说明，同一对象的并发修改需要调用方同步；`const` 成员可并发调用。借用、`decode_step` 三态与异常/值错误的跨头总述见[通用契约](#2-通用契约)。

### 4.1 [`"ruvia/borrowed_text.h"`](../ruvia-http/include/ruvia/borrowed_text.h)
<a id="api-borrowed-text-h"></a>

留存文本或序列时，用 `borrowed_text` 或 `borrowed_span<T>` 拒绝临时所有者；只在调用中读取列表时，用 `argument_list<T>`。

#### 4.1.1 `class borrowed_text`

与 `std::string_view` 等大，可平凡传值。构造和赋值接受 `string_view`、NUL 结尾的 `const char*` 或任意 traits/allocator 的 `basic_string<char>` 左值。默认或空指针得到 `data() == nullptr`、长度为零的视图；能否使用空文本由消费方决定。相等比较按字节，空指针视为空文本。

拒绝拥有字符的连续容器右值，包括 `const` 右值和 `std::move(s)`。先保存字符串，再借用到读完或复制完成。显式转换为 `string_view` 不延长寿命。

#### 4.1.2 `template <typename element_type> class borrowed_span`

接受 `span<T>`、`span<const T>`（含右值）和匹配的连续容器左值。拒绝 `initializer_list` 与非 `borrowed_range` 容器右值。迭代器不依赖包装对象，但源容器重分配、移动或销毁后可能失效。

访问规则同 `std::span<const T>`。空序列调用 `front()`、`back()` 或下标越界均为未定义行为。

```cpp
static constexpr std::array<std::string_view, 2> columns{"id", "name"};
options.columns_ = columns;                    // 具名 owner：接受
// options.columns_ = {"id", "name"};           // initializer_list：编译期拒绝
// options.columns_ = std::vector<...>{...};    // 临时容器：编译期拒绝
```

#### 4.1.3 `template <typename element_type> class argument_list`

按值传入，不可复制、移动或留存。允许花括号列表和临时容器，因为调用返回前已读完。`span()`、`begin()`、`end()`、`operator[]` 只接受左值，下标越界是未定义行为。

#### 4.1.4 `class static_text`、`class static_bytes` 与 `borrowed_bytes`

- **`static_text`**：`consteval` 构造函数在编译期校验静态存储字符数组或 `std::string_view`，拒绝栈局部或运行期存储；数组构造仅剥离末尾单个 NUL 终结符（若 `literal[n - 1] == '\0'`），保留内嵌 NUL；提供 `view() -> std::string_view` 与 `bytes() -> byte_view`。
- **`static_bytes`**：`consteval` 构造函数在编译期校验静态存储 `const std::byte (&)[n]` 或 `byte_view`；提供 `view() -> byte_view` 与等价的 `bytes() -> byte_view`。
- **`using borrowed_bytes = borrowed_span<std::byte>;`**：防悬垂只读二进制字节切片，拒绝右值 `std::vector<std::byte>` / `std::array<std::byte, N>` 与 `std::initializer_list<std::byte>`。

#### 4.1.5 ASCII 比较与唯一查找 `unique_lookup`

| 符号 | 语义 |
| --- | --- |
| `http_ascii_to_lower(c)` | 仅把 `A`–`Z` 转为小写，其余字节原样返回。 |
| `http_ascii_equals_ignore_case(left, right)` | 长度相同且逐字节 ASCII 不区分大小写相等时为 `true`；非 ASCII 字节按原值比较。字段名匹配统一使用此函数。 |
| `http_ascii_starts_with_ignore_case` / `http_ascii_ends_with_ignore_case` | 按上述 ASCII 不区分大小写规则判断前缀 / 后缀；`prefix` / `suffix` 长于 `text` 时为 `false`。 |
| `http_ascii_lowercase(text)` | 返回 ASCII 字母小写化后的拥有型副本，其他字节保留；可能抛 `std::bad_alloc`。 |
| `unique_lookup<T>` | 在允许重名的集合中查找单个名称的结果（接收字段、JSON 对象成员、SQL 结果列共用此模板）。`value_` 仅在 `status_ == found` 时有意义；视图或指针类型的 `value_` 借用被搜索的存储。 |
| `add_occurrence(value)` | 状态迁移 `absent → found(value) → repeated`（清空 `value_`）；`repeated` 为终态。 |

| `unique_lookup_status` 成员（底层 `unsigned char`） | 含义 |
| --- | --- |
| `absent` (0) | 没有该名称。 |
| `found` (1) | 恰好出现一次，`value_` 为其值。 |
| `repeated` (2) | 出现两次及以上；不解析为其中任何一次出现。 |

---

### 4.2 [`"ruvia/checked_integer.h"`](../ruvia-http/include/ruvia/checked_integer.h)
<a id="api-checked-integer-h"></a>

本库所有强类型受检整数的唯一机制：在原始整数域内先校验再窄化，因此负数或更宽的输入无法回绕成被接受的值，且不提供回到整数的隐式转换；同时提供通用的正整数尺寸强类型 `positive_size`。

#### 4.2.1 `template <...> class checked_integer`

只接受 `standard_integer`，不接受 `bool`、字符、浮点、枚举或依赖隐式转换的类型。不要预先窄化，否则无法识别负数或超宽值。

- 本地构造越界抛 `std::invalid_argument`；常量求值时直接编译失败。
- 外部输入用 `try_from_value()`，越界返回 `nullopt`。它和 `is_valid_value()` 都不抛异常。
- 用 `value()` 显式取原始值。同一派生类型按数值强排序，不同派生类型不能比较或相互赋值。

派生类以自身为模板参数公开继承 `checked_integer`，用 `using checked_integer::checked_integer;` 继承构造函数。策略的静态成员决定行为：

| 成员 | 作用 |
| --- | --- |
| `is_valid_value(value)` | 在原始整数类型上检查值域，须为 `constexpr`、`noexcept`。 |
| `invalid_value_message` | 构造失败时的异常消息。 |
| `implicit_conversion` | 是否允许从整数隐式构造。 |
| `default_value` | 默认初值；省略则不可默认构造。 |

| 类型 | 表示类型 | 所在头 |
| --- | --- | --- |
| `positive_size` | `std::size_t` | [`"ruvia/checked_integer.h"`](#api-checked-integer-h) |
| `port_number` | `std::uint16_t` | [`"ruvia/ip_address.h"`](#api-ip-address-h) |
| `http_status_code` | `std::uint16_t` | [`"ruvia/http_status.h"`](#api-http-status-h) |
| `http_content_length` | `std::uint64_t` | [`"ruvia/http_content_length.h"`](#api-http-content-length-h) |
| `http_priority_urgency` | `std::uint8_t` | [`"ruvia/http_priority.h"`](#api-http-priority-h) |
| `websocket_close_code` | `std::uint16_t` | [`"ruvia/websocket_frame.h"`](#api-websocket-frame-h) |

ruvia-web 另有基于同一机制的强类型，见 [ruvia-web](ruvia-web.md)。

#### 4.2.2 `class positive_size`

用于连接池容量、应答字节预算与嵌套深度上限等配置的严格正整数尺寸强类型（底层 `std::size_t`，可平凡复制且大小等同 `std::size_t`）：

| 策略项 | 契约 |
| --- | --- |
| 合法值域 | 严格大于 `0` 且在 `std::size_t` 可表示范围内的任意标准整数（`std::cmp_greater(value, 0) && std::in_range<std::size_t>(value)`）；零、负数或超宽值被拒绝。 |
| 默认构造 | 允许；默认值为 `1`。 |
| 构造隐式性 | 隐式构造（`implicit_conversion == true`），便于配置聚合字面量赋值；仍受 `standard_integer` 约束，编译期拒绝 `bool`、字符类型、浮点与枚举，且不隐式转回整数。 |
| 异常与容错 | 构造函数拒绝非法值时抛 `std::invalid_argument("configured size must be greater than zero")`；无异常入口为 `positive_size::try_from_value(value)`，解包使用 `value()`。 |

---

### 4.3 [`"ruvia/decimal_text.h"`](../ruvia-http/include/ruvia/decimal_text.h)
<a id="api-decimal-text-h"></a>

通用十进制文本原语（不限于 HTTP）：严格整数与有限浮点解析、饱和解析与加法、整数与浮点格式化。全部为头内模板或 `constexpr`/`inline` 函数。

#### 4.3.1 自由函数与常量

| 符号 | 语义 |
| --- | --- |
| `parse_integer<T>(text)` | 唯一严格十进制整数解析（基于 `std::from_chars`，基数 10）。空输入、空白、前导 `+`、尾随字符或越界返回 `std::nullopt`；前导 `-` 仅对有符号类型有效，因此无符号结果恰为 `1*DIGIT`。`T` 不得是 `bool` 或字符类型。 |
| `parse_finite_float<T>(text)` | 解析完整的十进制浮点数，支持科学计数法。空输入、空白、前导 `+`、尾随字符、超出 `T` 的可表示范围、NaN 或无穷大均返回 `std::nullopt`。 |
| `saturating_add(left, right)` | 无符号整数唯一饱和加法：返回和，若回绕则返回该类型最大值。 |
| `accumulate_decimal_digit(value, digit, maximum)` | 把一位十进制数字 `digit`（0–9）追加到 `value` 末尾（`value * 10 + digit`），结果饱和到 `maximum`。前置条件：`value <= maximum`。供无法一次拿到整段数字的流式解析器逐位调用。 |
| `parse_saturating_decimal(digits, maximum)` | 解析溢出时钳制到上界的 `1*DIGIT` 字段（delta-seconds、`Max-Forwards`、字节范围位置等）：空输入或任一非数字字节返回 `std::nullopt`，否则返回饱和到 `maximum` 的值。 |
| `max_decimal_size` | `20`：64 位整数十进制形式的最大长度（`std::uint64_t` 最大值的 20 位，或 `std::int64_t` 最小值的符号加 19 位）。 |
| `decimal_size(value)` | `value` 的十进制位数（`0` 为 1）。 |
| `format_decimal(output, value)` | 唯一整数切片格式化入口：把 `value` 的十进制形式写到 `output` 开头并返回该前缀（借用 `output`）。有符号类型保留符号，所有宽度先扩宽到 64 位。已用 `decimal_size()` 量好精确切片的写入方应复制该结果，而不是在目标处就地格式化。 |
| `append_decimal(output, value)` | 唯一字符串追加入口：追加 `value` 的十进制形式；仅可能因分配失败抛出。 |
| `append_number(output, value, error_message)` | 追加算术值的最短十进制形式：整数走 `append_decimal`（不会失败）；浮点使用 `std::to_chars` 最短往返表示，格式化失败抛 `std::logic_error(error_message)`。 |
| `append_finite_number(output, value, finite_error_message, format_error_message)` | 浮点专用：NaN 或无穷大在修改 `output` 之前抛 `std::invalid_argument(finite_error_message)`，否则同 `append_number(output, value, format_error_message)`。 |

---

### 4.4 [`"ruvia/utf8.h"`](../ruvia-http/include/ruvia/utf8.h)
<a id="api-utf8-h"></a>

UTF-8 良构性的唯一判定点，被 WebSocket 文本与关闭原因、SSE 字段及上层文本协议共用。全部 `constexpr`、`noexcept`、零分配。

#### 4.4.1 类型与自由函数

| 符号 | 语义 |
| --- | --- |
| `utf8_sequence::length_` | 良构序列的字节数；不良构时为首个非法字节之前的最大子部分（Unicode 3.9 定义 D93b）的字节数。总是 `>= 1`。无默认成员初始化。 |
| `utf8_sequence::well_formed_` | 序列是否良构。 |
| `scan_utf8_sequence(input, i)` | 前置条件：`i < input.size()`。按 Unicode 3.9 表 3-7 分类从 `input[i]` 开始的序列：单字节 ASCII（`< 0x80`）返回 `{1, true}`；多字节序列拒绝过长形式（`C0`/`C1`、`E0 80–9F`、`F0 80–8F`）、UTF-16 代理（`ED A0–BF`）、超过 U+10FFFF（`F4 90–..`、`F5` 及以上）、游离或截断的续字节。调用方据 `length_` 推进，例如写出时每个最大子部分替换为一个 U+FFFD。 |
| `is_valid_utf8(value)` | 整段是否为良构 UTF-8；ASCII 字节按字宽批量快速跳过。 |
| `utf8_codepoint_count(value)` | 统计 Unicode 标量值个数；不良构的最大子部分按 Unicode 3.9 D93b 计为 1 个 U+FFFD 替换标量值。 |
| `utf8_prefix(text, max_bytes)` | 单遍返回不超过字节上限的最长良构码点前缀；遇非法或截断序列即停止，零分配借用输入，拒绝临时拥有型字符串。 |

---

### 4.5 [`"ruvia/binary_text_encoding.h"`](../ruvia-http/include/ruvia/binary_text_encoding.h)
<a id="api-binary-text-encoding-h"></a>

十六进制与 Base64（RFC 4648）的唯一编解码实现，供百分号编码、令牌/摘要编码、Model `bytes` 与 JWS 等使用。编码器支持输出与输入任意重叠（含就地）。

#### 4.5.1 十六进制

| 符号 | 语义 |
| --- | --- |
| `decode_hex_nibble(c)` | 解码一位十六进制数字（大小写均可），非十六进制字符返回 `-1` |
| `lower_hex_digit(value)` / `upper_hex_digit(value)` | 把 `value` 低 4 位编码为小写 / 大写十六进制字符 |
| `decode_hex(input, output)` | 大小写兼容的零分配批量解码；奇数长度、`output` 容量不足或 `output` 起点严格落在未读 `input` 内部时在写入前即返回 `std::nullopt`；支持从输入起点就地解码。若输入中途遇到非法十六进制字符则返回 `std::nullopt`，此时 `output` 前缀可能已被写入已解码字节（不回滚 `output` 原内容） |
| `is_lower_hex(input, required_length)` | 恰好指定十六进制位数且仅含 `0-9a-f` |
| `encode_lower_hex(output, bytes)` / `encode_upper_hex(output, bytes)` | 向 `output` 开头写 `2 * bytes.size()` 个字符并返回借用切片；`output` 过小时在写入前抛 `std::invalid_argument`；支持任意重叠与就地编码 |
| `append_lower_hex(output, bytes)` / `append_upper_hex(output, bytes)` | 追加编码结果，支持 `bytes` 别名 `output`；长度溢出抛 `std::length_error` 且保留 `output` |
| 单参 `encode_lower_hex(bytes)` / `encode_upper_hex(bytes)` | 返回拥有型十六进制 `std::string` |

#### 4.5.2 Base64

- **编码与解码枚举分离**：编码端使用 `base64_charset`（`standard` `+/`、`url_safe` `-_`）与 `base64_padding`（`required` `=` 补齐 4 的倍数、`forbidden` 无 `=`），在类型层排除 `both`/`optional`；解码端使用 `base64_decode_charset`（增 `both`）与 `base64_decode_padding`（增 `optional`）。缓冲不足或非法枚举值在写入前抛 `std::invalid_argument`；`base64_encoded_size`（及内部调用它的 `base64_encode`）在编码长度超出 `std::size_t` 时抛 `std::length_error`。
- **`base64_encode`**：写入 `output` 开头并返回切片（支持任意重叠与就地编码），或单参直接返回拥有型 `std::string`。
- **`base64_encoder`**：不可复制或移动，借用的 `output` 必须比编码器长寿。每次 `append` 立即把完整三字节组追加到原有输出，仅暂存剩余的 0–2 字节；输入可以引用当前输出（含末尾 NUL）。`finish()` 写入尾组并按选项补齐，重复调用无效。结束后再 `append` 抛 `std::logic_error`；析构不自动结束。
- **`base64_decode`**：零分配规范解码（RFC 4648 §3.5 拒绝单字符末量子与非零未用位），返回解码字节数或 `std::nullopt`。`output` 容量不足、非法枚举选项或 `output` 起点严格落在未读 `input` 内部时在写入前返回 `std::nullopt`；输入中途遇到非法 Base64 字符或非法末量子返回 `std::nullopt` 时，`output` 前缀可能已被写入已解码字节（不回滚 `output` 原内容）。

```cpp
std::string output;
ruvia::base64_encoder encoder(output);
for (std::string_view node : nodes) {
    encoder.append(node);
    encoder.append("\n");
}
encoder.finish();  // 等同于对所有行连同换行符一次编码，无须拼装完整明文
```

---

### 4.6 [`"ruvia/url_encoding.h"`](../ruvia-http/include/ruvia/url_encoding.h)
<a id="api-url-encoding-h"></a>

URL 百分号/表单编解码、RFC 3986 URI-reference 补全转义编码、路由使用的路径规范形式比较与 `application/x-www-form-urlencoded` 对遍历。

#### 4.6.1 `enum class url_decode_mode`

| 成员 | 值 | 含义 |
| --- | --- | --- |
| `percent` | 0 | RFC 3986 pct-encoded 解码；`+` 为字面字符，畸形转义使解码失败。 |
| `path` | 1 | 同 `percent`，另外若转义解出 `/` 或 `\` 则失败，使解码后的路径文本不会出现路由与路径作用域中间件（仅按字面 `/` 分段）未曾看到的段边界。 |
| `form` | 2 | `application/x-www-form-urlencoded`：`+` 解为空格；与 WHATWG percent-decode 算法一致，不构成有效转义的 `%` 保留为字面字符。 |
| `strict_form` | 3 | `+` 解为空格，同时拒绝畸形 `%`；无需先校验再解码。 |

#### 4.6.2 百分号编解码

| 符号 | 语义 |
| --- | --- |
| `has_url_encoding(value, mode)` | 是否含需解码的字符：`percent`/`path` 只看 `%`，`form`/`strict_form` 看 `%` 或 `+`。不校验转义合法性。 |
| `decode_percent_byte(input, index)` | 解码从 `input[index]` 开始的 `%HH` 三元组（RFC 3986 §2.1）；三元组被截断、不以 `%` 开始或含非十六进制数字时返回 `std::nullopt`。`index` 越界同样返回 `std::nullopt`。 |
| `is_uri_unreserved_byte(byte)` | RFC 3986 §2.3 unreserved：`ALPHA / DIGIT / "-" / "." / "_" / "~"`。这些字节编码与否等价（§6.2.2.2），编码器保持其字面形式。 |
| `append_percent_byte(output, byte)` | 追加规范的大写三元组 `%HH`；哪些字节需要转义由调用方决定。失败（分配）时 `output` 不变。 |
| `percent_encode_uri_reference(reference, storage)` | 为应用提供的 RFC 3986 URI-reference（例如 `Location` 字段值）补全转义：对在其位置不能字面出现的字节做百分号编码。已有的良构三元组与合法字节逐字节保留，因此正确编码的引用不会被二次编码（§2.4）。`[`、`]` 仅作为 authority 的 IP-literal 定界符保留；相对路径引用的第一段中的 `:` 被编码（§4.2）；userinfo 内的 `@` 被编码，只保留定界用的 `@`（§3.2.1）；只有第一个 `#` 开始片段。无需编码时返回 `reference` 本身且不分配；否则编码结果替换 `storage` 内容并返回其视图。失败（分配或长度错误）保留 `storage` 原内容。 |
| `percent_encode_url_component(text, storage)` | 单组件编码：仅保留 unreserved 字节，其余（含 `%`、`+`、分隔符、UTF-8 字节）转为大写 `%XX`；空格为 `%20`。无需转义时直接借用输入，否则原子替换 `storage`；支持输入别名。 |
| `is_valid_url_encoding(value)` | 每个 `%` 是否都开始一个合法三元组。 |
| `decode_url_bytes(input, output, mode)` | 按 `mode` 解码并返回写入字节数。编译期和运行期均支持就地、前移和不重叠解码；若 `output` 起点严格位于 `input` 内部，写入前即返回 `std::nullopt`。模式拒绝输入或输出容量不足时也返回 `std::nullopt`，此时可能已写入解码前缀。 |
| `decode_url_component(text, storage, mode)` | 按 `mode` 解码一个 URL 组件。无可解码内容时返回 `text` 本身且不分配；否则解码字节替换 `storage` 内容并返回其视图；`mode` 拒绝时返回 `std::nullopt`，保留 `storage` 的原内容和容量。 |

`decode_url_component()` 与 `percent_encode_uri_reference()` 的借用规则：

- 文本参数为 [`borrowed_text`](#api-borrowed-text-h)：字符串字面量、`std::string_view` 和命名的 `std::string` 可直接传入；临时拥有型字符串（含 `const` 右值）无论内容是否需要转换都在编译期被拒绝。
- 返回值可能借用原始输入，也可能借用 `storage`；两者的 owner 都必须覆盖结果的消费，不要根据某次内容是否需要转换来推断寿命。需要独立结果时在 owner 仍有效期间复制视图。
- 输入可以别名 `storage`（例如对 `storage` 自身的内容就地解码或编码）。

```cpp
std::string storage;
const std::string raw = "a%20b";
if (const auto decoded = ruvia::decode_url_component(raw, storage)) {
    // *decoded == "a b"，借用 storage；raw 与 storage 须活到 *decoded 用完。
}
// ruvia::decode_url_component(std::string("a%20b"), storage);  // 编译期拒绝
```

#### 4.6.3 路径规范形式

origin-form 路径的唯一规范身份，路由匹配、路径作用域中间件与回退、解码后的路由参数共用。路径只按字面 `/` 分段，每段取其百分号解码后的字节。因此十六进制大小写与编码的 unreserved 字符不会使两种拼写不同（RFC 3986 §6.2.2.1、§6.2.2.2），编码的 `%2F` 留在所在段内而不成为边界。该形式有意比 RFC 3986 等价更粗：编码的保留字符等于其字面形式（`%3A` 与 `:`），因为从两种拼写解码出的参数值相同；RFC 9110 §4.2.3 只禁止把等价 URI 拆到不同资源，不禁止合并不等价者。

| 符号 | 语义 |
| --- | --- |
| `uri_path_separator_unit` | `0x100`：字面 `/` 的规范单元，与任何字节值（0–255）不同。 |
| `next_uri_path_unit(path, index)` | 前置条件 `index < path.size()`。返回 `path[index]` 处的规范单元并把 `index` 推进过它：字面或解码后的字节（0–255）、字面 `/` 返回 `uri_path_separator_unit`、畸形转义返回 `-1`（仅推进 1 字节）。 |
| `compare_uri_paths(left, right)` | 按规范单元三路比较，返回负数、零或正数（同 `std::string_view::compare` 的符号约定）。对良构路径是全序，与 `uri_paths_equivalent` 一致，可用于有序查找。 |
| `uri_paths_equivalent(left, right)` | 两路径（或两段）规范形式是否相同；畸形转义永不相等；不含 `%` 的拼写逐字节比较。 |

#### 4.6.4 表单对遍历

单遍扫描 `input`：以 `&` 分段，以段内第一个 `=` 分隔名称和值；无 `=` 时值为空。按输入顺序访问各对，保留重复名称。传给访问器的是借用 `input` 的原始视图，不解码、不校验百分号转义。访问器返回 `false` 时提前停止，函数也返回 `false`；返回 `void` 时遍历全部对，函数返回 `true`。访问器异常原样传播。

- **空段策略**：`url_empty_pair_policy::preserve` 对每个空段调用一次访问器，包含首尾 `&` 与 `&&`；空输入产生一对空名称/空值。默认 `skip` 不变。

---

### 4.7 [`"ruvia/ip_address.h"`](../ruvia-http/include/ruvia/ip_address.h)
<a id="api-ip-address-h"></a>

与 socket 库无关的端口、IP 地址、端点与 CIDR 值类型，供 authority、客户端 IP 提取、PROXY 协议与 Web 端点配置共用。

#### 4.7.1 `class port_number`

[受检整数](#api-checked-integer-h)，允许隐式构造，默认 `0`。越界抛 `std::invalid_argument("port number must be in 0..65535")`。

显式 `0` 不等于缺省，含义由使用方决定。例如 [`http_authorities_equal()`](#api-http-authority-h) 的默认端口为 `nullopt` 时，省略或空端口只与省略或空端口相等，不匹配 `:0`。

#### 4.7.2 `enum class ip_address_family` 与 `class ip_address`

| 成员 | 值 | 含义 |
| --- | --- | --- |
| `ip_address_family::ipv4` | 0 | IPv4，4 字节地址。 |
| `ip_address_family::ipv6` | 1 | IPv6，16 字节地址，可带数字 zone。 |

`ip_address` 以网络字节序保存数字地址。IPv6 地址可带数字 zone（RFC 4007 §11，用于链路本地对端）；`%0` 等同于省略 zone，格式化时不写出。该默认区域规则只适用于地址与端点文本，URI、Forwarded 和网络前缀仍不接受 zone（RFC 9844 §3）。IPv4 映射的 IPv6 地址（RFC 4291 §2.5.5.2）在此是独立的 IPv6 值；要把它当作 IPv4 的消费者须显式规范化。

| 成员 | 语义 |
| --- | --- |
| 默认构造 | `0.0.0.0`（IPv4）。 |
| `ipv4(bytes)` / `ipv6(bytes, scope_id)` | 由网络序字节构造。 |
| `try_parse(text)` | 解析完整地址字面量：不带前导零的点分十进制 IPv4，或 RFC 4291 §2.2 IPv6 文本并可带数字 `%zone`。方括号、端口、首尾空白与内嵌 NUL 均返回 `std::nullopt`。 |
| `ip_address(text)` | 本地严格解析构造（`explicit`）：语法与 `try_parse(text)` 完全一致，非法文本抛 `std::invalid_argument`。 |
| `family()` / `scope_id()` | 地址族与 zone（IPv4 恒为 0）。 |
| `bytes() const&` | IPv4 返回 4 字节、IPv6 返回 16 字节的网络序视图，借用 `*this`；右值重载 `= delete`，拒绝从临时地址取借用。 |
| `is_ipv4_mapped()` | 是否为无 zone 的 `::ffff:a.b.c.d`。 |
| `normalized_ipv4()` | 若是 IPv4 映射地址返回对应 IPv4，否则返回自身。 |
| `ipv4_uint32()` | 原生 IPv4 的网络序数值（`a.b.c.d == 0xaabbccdd`）；IPv6 返回 `nullopt`，映射地址须显式 `normalized_ipv4()`。 |
| `is_loopback()` / `is_multicast()` / `is_link_local()` | 按地址族分类；无 scope 的 IPv4-mapped IPv6 按 IPv4 分类。 |
| `is_public_unicast()` | 固定的保守特殊用途排除策略，不代表路由可达性。IPv4 排除未指定、私有、共享、回环、链路本地、文档、基准、多播及保留段；IPv6 只接受 `2000::/3`，再排除协议分配、文档、6to4 与旧 6bone 段。具体网段在公开头维护；带 scope 始终返回假。 |
| `max_text_size` | `50`：最长文本（8 组 4 位十六进制、7 个冒号、`%` 加 10 位 zone）。 |
| `format_to(output)` | RFC 5952 文本：IPv4 点分十进制；IPv6 小写十六进制并压缩最长的零组，IPv4 映射写成 `::ffff:a.b.c.d`，RFC 6052 的 `64:ff9b::/96` 写成 `64:ff9b::a.b.c.d`，仅非零 zone 写成 `%<scope>`。写到 `output` 开头并返回该前缀（借用 `output`），不分配。 |
| `to_string()` | 同 `format_to()` 的拥有型字符串。 |
| `operator==` / `operator<=>` | 按成员（地址族、字节、zone）的默认比较。 |

#### 4.7.3 `class ip_endpoint`

一个传输端点的地址与受检端口 `port_number`（默认 `0.0.0.0`、端口 `0`）。端口 `0` 表示端口未知（例如未记录端口的转发客户端地址）。`try_parse` / `ip_endpoint(text)` 解析 `"<ipv4>:<port>"` 或 `"[<ipv6>]:<port>"`（含可选数值 `%zone`），`format_to` / `to_string` 格式化回对应规范文本，例如 `[fe80::1%0]:80` 写成 `[fe80::1]:80`；`operator==` 与 `operator<=>` 逐成员比较。

#### 4.7.4 `class ip_cidr`

IPv4 或 IPv6 CIDR 前缀块（或不带前缀的单个地址，视为全宽前缀）。保留原生地址族与前缀宽度，严格要求主机位为零（Fail-Closed 类不变量）；IPv4 块同时匹配原生 IPv4 与无 scope 的 IPv4-mapped IPv6。

| 成员 | 语义 |
| --- | --- |
| 默认构造 | `0.0.0.0/32`（IPv4，前缀 32 位，只匹配 `0.0.0.0`）。 |
| `try_parse(text)` / `ip_cidr(text)` | 解析 `address` 或 `address/prefix`；前缀不超过 32（IPv4）或 128（IPv6），拒绝多位前缀的前导零、非零主机位及全部 IPv6 zone 拼写（含 `%0`）。非法时 `try_parse` 返回 `nullopt`，构造函数抛 `std::invalid_argument`。 |
| `try_from_value(address, prefix_length)` / `ip_cidr(address, prefix_length)` | 受检标准整数前缀宽度构造；拒绝非零主机位、非零 IPv6 zone 及越界或负整数，非法时分别返回 `nullopt` 或抛 `std::invalid_argument`。 |
| `contains(address)` | IPv4 块匹配原生 IPv4 或无 scope 的映射地址。IPv6 块忽略对端 IPv6 scope，原生 IPv4 按 `::ffff:a.b.c.d` 比较，因此 `::/0` 也包含 IPv4。仅需同族匹配时使用 `ip_prefix`。 |
| `contains(address_text)` | 先 `ip_address::try_parse`；无法解析时返回 `false`。 |
| `operator==` | 按保存的网络与前缀长度比较。 |
| `family()` / `network_address()` / `prefix_length()` | 原地址族、网络地址与前缀长度（位），无需重新切分文本。 |
| `first_address()` / `last_address()` | 包含两端的完整地址区间，不扣除网络地址或广播地址；`/0` 与全宽前缀同样适用。 |
| `format_to(output)` / `to_string()` | 格式化为 `<network_address>/<prefix_length>` 规范文本。 |

#### 4.7.5 `class ip_prefix`

带显式 `/<prefix_length>` 且保留主机位的 IPv4 / IPv6 前缀表示（如 PostgreSQL `inet` / `cidr` 值类型）。

| 成员 | 语义 |
| --- | --- |
| 默认构造 | `0.0.0.0/32`（Fail-Closed 单地址前缀，不匹配全网 IPv4）。 |
| `try_parse(text)` / `ip_prefix(text)` | 要求显式 `address/prefix_length` 后缀，保留非零主机位，拒绝全部 IPv6 zone 拼写（含 `%0`）；非法时 `try_parse` 返回 `nullopt`，构造函数抛 `std::invalid_argument`。 |
| `try_from_value(address, prefix_length)` / `ip_prefix(address, prefix_length)` | 受检标准整数（`standard_integer`，编译期拒绝 `bool`、字符类型 `char`/`wchar_t`/`char8_t`/`char16_t`/`char32_t` 与浮点）前缀宽度构造；拒绝非零 IPv6 zone 及越界或负整数，非法时分别返回 `nullopt` 或抛 `std::invalid_argument`。 |
| `family()` / `address()` / `prefix_length()` / `has_host_bits()` / `masked()` | 地址族、原始地址、前缀长度、是否含非零主机位、主机位清零后的规范网络前缀。 |
| `network_address()` / `first_address()` / `last_address()` | 屏蔽主机位后的网络首地址与网段末地址（与 `ip_cidr` 对称）。 |
| `contains(address)` / `contains(address_text)` | 同地址族前缀包含判定（忽略本前缀主机位与对端 IPv6 scope；IPv4-mapped IPv6 若需匹配 IPv4 前缀须先调 `address.normalized_ipv4()`）。 |
| `format_to(output)` / `to_string()` | 格式化为 `<address>/<prefix_length>` 规范文本。 |

---

### 4.8 [`"ruvia/decode_step.h"`](../ruvia-http/include/ruvia/decode_step.h)
<a id="api-decode-step-h"></a>

所有增量解析器/解码器共用的单步结果与生命周期契约。各族结果类型是 `decode_step` 的实例（共享备选项加本族负载类型），各族错误枚举保持独立并由 `decode_failure<E>::error()` 给出。

#### 4.8.1 `enum class codec_state` 与处理器生命周期

| 成员 | 值 | 含义 |
| --- | --- | --- |
| `active` | 0 | 可继续接收输入。 |
| `finished` | 1 | 已完整处理一条消息/一个编码体。 |
| `failed` | 2 | 遇到数据错误（或资源错误）后停止。 |

有状态处理器统一暴露 `codec_state state()` 与显式 `reset()`。只有 `reset()` 能让 `finished` 或 `failed` 的处理器回到 `active`；在此之前处理器不再接收输入，按下表处理后续调用（无状态单步读帧函数如 [`websocket_try_read_frame`](#api-websocket-frame-h) 也复用 `decode_step` 返回形状）：

| 类别 | 成员 | 终态后再次调用 |
| --- | --- | --- |
| 终态结果供提取的解析器与有状态编码器 | [`http1_server_request_parser`](#api-http1-server-request-h) 与 [`http1_client_response_parser`](#api-http1-client-response-h) 的 `parse()`、[`proxy_protocol_parser`](#api-proxy-protocol-h) 与 [`sse_parser`](#api-http-server-sent-events-h) 的 `parse()`、[`multipart_parser::feed()`](#api-http-multipart-h)、[`http_content_encoder`](#api-http-content-codec-h) 的 `write()` / `finish()` / `encode()` | 抛 `std::logic_error`（`http_content_encoder` 在非初始已写入态调用 `encode()` 亦抛 `std::logic_error`；异常失败进入 `codec_state::failed` 后须 `reset()`）。 |
| 流式解码器 | [`http_content_decoder`](#api-http-content-codec-h)、[`http1_chunked_body_decoder`](#api-http1-chunked-body-h)、[`http_transfer_coding_stack_decoder`](#api-http-transfer-coding-h)、[`http1_body_decoder`](#api-http1-message-body-h)、[`http_capsule_decoder`](#api-http-capsule-h) 的 `decode()` / `feed()` / `poll()`，以及 `multipart_parser::poll()` | 重放同一终态结果，`consumed_bytes()` 为 0，状态不变。 |

#### 4.8.2 备选项类型

| 类型 | 语义 |
| --- | --- |
| `decode_need_input` | 本步已消费能用的字节，需要更多输入。 |
| `decode_complete` | 处理器完成了消息，本步不携带其他负载。 |
| `decode_output` | 解码出的字节切片；`text()` 与 `bytes()` 分别以 `std::string_view` 和 `byte_view` 借用产出它的解码器所指明的存储（其输入或调用方的 scratch），有效期以该解码器的契约为准。构造时拒绝临时拥有型字符串和字符初始化列表。 |
| `decode_failure<error_type>` | 数据错误，携带报告它的族的错误枚举，由 `error()` 读取。 |

#### 4.8.3 `template <typename... alternative_types> class decode_step`

一次增量解析/解码调用的结果：本步消费的输入字节数，加上本族备选项之一。

| 成员 | 语义 |
| --- | --- |
| 构造 | `alternative_type` 必须恰为某个 `alternative_types`（不做隐式转换）。类别在构造时固定。 |
| 复制/移动构造 | 默认；复制/移动赋值 `= delete`，结果不可被改写为另一类别。 |
| `consumed_bytes()` | 本步消费的输入字节数。调用方从输入中丢弃这么多字节，其余保留到下一次调用。 |
| `get_if<T>() const&` / `get_if<T>() &` | 持有 `T` 时返回指向它的指针，否则 `nullptr`；指针借用该 step 对象。非 `const` 左值重载用于从拥有型负载中提取（负载的 `take_*() &&` 须经仍持有它的 step 调用）。 |
| `get_if<T>() const&& = delete` | 拒绝从临时 step 取借用指针；先把结果保存为命名变量。 |
| `with_consumed_bytes(n)` | 返回同一备选项、消费字节数为 `n` 的副本，供在自身分帧之后组合另一解码器的解码器使用。 |

```cpp
const auto step = decoder.decode(input, /* ... */);
input.remove_prefix(step.consumed_bytes());
if (const auto* out = step.get_if<ruvia::decode_output>()) {
    consume(out->text());
} else if (step.holds<ruvia::decode_need_input>()) {
    // 读取更多字节后以剩余输入加新字节再次调用
}
```

---

### 4.9 [`"ruvia/http_io_buffer.h"`](../ruvia-http/include/ruvia/http_io_buffer.h)
<a id="api-http-io-buffer-h"></a>

可复用缓冲的保留上限，以及面向传输输入的字节缓冲 `http_io_buffer`（可读窗口后接可写空间，扩容不初始化即将被读覆盖的字节）。

#### 4.9.1 保留上限

| 符号 | 语义 |
| --- | --- |
| `http_retained_string_bytes` | `4096`：可复用的 worker 本地临时字符串与缓冲（头部、客户端写缓冲）排空后保留的最大存储。更大的存储归还分配器，避免一次大消息长期占据空闲连接或 worker；不超过上限的缓冲复用而不重分配。 |
| `http_clear_string_retaining_small(target, retained_bytes)` | 清空 `target`；若 `capacity()` 超过 `retained_bytes` 则释放其存储（换成空字符串）。 |

#### 4.9.2 `class http_io_buffer`

一次读操作填充 `prepare()` / `prepare_bytes()` 或 `prepare_spare()` / `prepare_spare_bytes()` 返回的 span，再以 `commit()` 发布实际写入的字节。未初始化字节永远不属于可读窗口。所有存储借用（`data()`、`view()`、`bytes()`、`mutable_bytes()`、`prepare()`、`prepare_bytes()`、`prepare_spare()`、`prepare_spare_bytes()`）只接受左值宿主，右值重载 `= delete`；存储必须存活到可读视图或可写 span 被消费为止，包括挂起中的异步 I/O。

| 成员 | 语义 |
| --- | --- |
| 默认构造 | 空，无存储。 |
| 移动构造 / 移动赋值 | 接管存储与窗口，源对象变为无存储的空缓冲；不分配。移动赋值释放目标原有存储并使其借用失效；自移动无操作。不可复制。 |
| `data()` / `view()` / `bytes()` / `mutable_bytes()` / `size()` / `empty()` | 当前可读窗口的字符指针、只读字符视图（`std::string_view`）、只读字节视图（`byte_view`）、可写字节视图（`mutable_byte_view`）及长度；借用访问器右值重载均为 `= delete`。 |
| `capacity()` | 不重分配可容纳的字节数，含可读字节。 |
| `capacity_after_write(bytes)` | 预测 `prepare(bytes)` 或追加同样字节数后的容量；不移动数据、不分配、不使借用失效。超出可寻址范围时抛 `std::length_error`。 |
| `prepare(bytes)` / `prepare_bytes(bytes)` | 返回恰好 `bytes` 个未初始化的可写字符（`std::span<char>`）或字节（`mutable_byte_view`），位于可读字节之后。已消费前缀覆盖存活字节且能腾出空间时先压缩，否则按几何级数增长以摊销小块读写。大小超出可寻址范围时抛 `std::length_error`；分配失败抛 `std::bad_alloc`，原窗口与已借用字节保留，可在恢复资源后重试。 |
| `prepare_spare()` / `prepare_spare_bytes()` | 返回当前可写尾部（`std::span<char>` 或 `mutable_byte_view`）而不增长；仅当尾部为空且已消费前缀覆盖存活字节时回收前缀。即使 `capacity() > size()` 也可能返回空 span：需要空间的读取方须先 `prepare(n)` / `prepare_bytes(n)`，并按实际 span 长度读取。 |
| `commit(bytes)` | 把可写空间的前 `bytes` 字节（调用方已写入）并入可读窗口；超过已准备空间时抛 `std::length_error` 且不改变状态。 |
| `append(std::string_view)` / `append(byte_view)` | 追加字节副本；输入可以别名本缓冲。若源完全位于可读窗口内且压缩后空间足够，直接复用存储，不分配。 |
| `consume(bytes)` | 丢弃前 `min(bytes, size())` 个可读字节，不移动数据。 |
| `reserve(bytes)` | 存储增长到至少 `bytes`（增长时恰为 `bytes`）；超出可寻址范围抛 `std::length_error`。 |
| `shrink_to(bytes)` | 释放超过 `max(size(), bytes)` 的存储。 |
| `clear()` | 丢弃全部可读字节，保留存储。 |
| `clear_retaining_small(retained_bytes)` | 丢弃全部可读字节，并把大于 `retained_bytes` 的存储归还分配器。 |

失效规则：`consume()` 只推进窗口，因此可读字节的视图在下一次 `prepare()`、`prepare_spare()`、`append()`、`reserve()`、`shrink_to()` 或 `clear_retaining_small()` 之前保持有效。压缩只在已消费前缀覆盖存活字节时移动数据，且优先使用已有的可写尾部。清空或重分配时先提交新状态再释放旧存储。

```cpp
ruvia::http_io_buffer buffer;
auto space = buffer.prepare(4096);
const std::size_t n = read_some(socket, space.data(), space.size());
buffer.commit(n);
const auto step = parser.parse(buffer.view());
buffer.consume(step.consumed_bytes());
```

---

### 4.10 [`"ruvia/http_protocol.h"`](../ruvia-http/include/ruvia/http_protocol.h)
<a id="api-http-protocol-h"></a>

跨协议共享的上限常量、显式有限/无限字节预算 `protocol_byte_limit`、协议错误异常 `http_protocol_error`、多路复用流标识 `http_stream_id` 与流结束标志 `http_stream_end` / `http_stream_ends`，以及 HTTP/1 请求头解析错误 `http_parse_error` 及其到响应状态的映射。

#### 4.10.1 常量

| 常量 | 值 | 含义 |
| --- | --- | --- |
| `max_http_header_bytes` | 65536（64 KiB） | 一个字段区段（头或 Trailer）的字节上限，按 [`http_field_section_budget`](#api-http-field-section-budget-h) 计费；也约束单个 chunk-size 行等。 |
| `max_http_header_fields` | 256 | 每个 HTTP/1 头或 Trailer 区段的字段行数上限，与字节上限同时生效；接收与生成均计入全部线面字段，包括自动生成的 `Host`、`Date` 与分帧字段。 |
| `default_max_buffered_body_bytes` | 16 MiB | 缓冲正文的默认上限。 |
| `default_max_websocket_message_bytes` | 16 MiB | WebSocket 消息的默认上限。 |
| `default_max_sse_event_bytes` | 16 MiB | `sse_parser` 组装单个 SSE 事件时可缓冲的字节数默认上限。 |
| `max_unprocessed_stream_resets` | 1000 | Rapid Reset 防线：每条连接最多容许 1000 次尚未抵消的对端复位。每条正常完成的流只抵消一次已有复位，计数不低于零，不能预存额度。超限以 HTTP/2 `ENHANCE_YOUR_CALM` 或 HTTP/3 `H3_EXCESSIVE_LOAD` 结束连接。 |

#### 4.10.2 `class protocol_byte_limit`

没有数值哨兵的协议字节上限：默认即不限量，配置的上限总是严格正数。

| 成员 | 语义 |
| --- | --- |
| 默认构造 / `unlimited()` | 不限量。 |
| `limited(bytes_value)` | 有限上限。仅接受标准整数（[`standard_integer`](#api-checked-integer-h)，编译期拒绝 `bool`、字符类型、浮点与枚举）并在窄化前检查：`bytes_value <= 0` 或超出 `std::size_t` 可表示范围时抛 `std::invalid_argument`（负数不会回绕成实际无界的正上限）；不要预先窄化。`SIZE_MAX` 仍是有限上限，不是无限哨兵。 |
| `is_limited()` / `maximum()` | 是否有限；有限时 `maximum()` 返回上限，否则 `std::nullopt`。 |
| `exceeds(bytes_value)` | 有限且 `bytes_value > maximum` 时为 `true`。 |
| `addition_exceeds(current, added)` | `current + added` 会溢出 `std::size_t` 时总为 `true`；否则在有限时判断和是否超过上限（`current` 已超限也为 `true`）。 |
| `read_ceiling()` | 读取上限：有限时为上限，无限时为 `SIZE_MAX`。 |

```cpp
.max_message_bytes_ = ruvia::protocol_byte_limit::limited(256 * 1024),
```

#### 4.10.3 `class http_protocol_error`

协议原语以响应状态拒绝输入时使用的异常/值，服务端驱动可把它映射到自身的应用错误模型。

| 成员 | 语义 |
| --- | --- |
| 构造 | `status` 为应答状态；`code` 为稳定的 snake_case 机器码（如 `"missing_host"`、`"conflicting_content_length"`），通过 [static_text](#api-borrowed-text-h) 在编译期要求静态存储期；`message` 只复制最多 127 字节的合法 UTF-8 前缀，遇到无效序列或放不下的码点即停止，以 NUL 结尾。不分配、不借用 `message`。 |
| `status()` / `code()` | 应答状态与机器码。 |
| `what()` | 返回借用异常对象内部存储的可读消息。 |

#### 4.10.4 `http_stream_id`、`enum class http_stream_end` 与 `http_stream_ends`

- `http_stream_id`：HTTP/2 与 HTTP/3 共用的 64 位无符号流标识符（`std::uint64_t`）。
- `http_stream_end` / `http_stream_ends`：跨协议流半关闭/帧尾结束标志（供 HTTP/2、HTTP/3、Capsule 解码与 WebSocket 握手复用）：`keep_open`（0）表示后续仍有帧或字节，`end_stream`（1）表示本方向流在此结束；`http_stream_ends(value)` 等价于 `value == http_stream_end::end_stream`。

#### 4.10.5 `enum class http_parse_error` 与 `make_http_protocol_error`

HTTP/1 服务端请求头解析（[`http1_server_request_parser`](#api-http1-server-request-h)）报告的错误。`make_http_protocol_error()` 给出服务端应答各错误时使用的 `http_protocol_error`；`code()` 与枚举成员名相同：

| 成员 | 值 | 含义 | 状态 |
| --- | --- | --- | --- |
| `header_too_large` | 0 | 请求头超过字节或字段行上限（第 257 行亦然）。 | 431 |
| `uri_too_long` | 1 | 请求目标过长。 | 414 |
| `invalid_request_line` | 2 | 请求行非法。 | 400 |
| `unsupported_http_version` | 3 | 不支持的 HTTP 版本。 | 505 |
| `invalid_request_target` | 4 | 请求目标非法。 | 400 |
| `invalid_header` | 5 | 字段行非法。 | 400 |
| `invalid_connection` | 6 | `Connection` 字段非法。 | 400 |
| `invalid_upgrade` | 7 | `Upgrade` 字段非法。 | 400 |
| `missing_host` | 8 | 缺少 `Host`。 | 400 |
| `invalid_host` | 9 | `Host` 非法。 | 400 |
| `invalid_content_length` | 10 | `Content-Length` 非法。 | 400 |
| `conflicting_content_length` | 11 | `Content-Length` 值互相冲突。 | 400 |
| `invalid_transfer_encoding` | 12 | `Transfer-Encoding` 非法。 | 400 |
| `unsupported_transfer_encoding` | 13 | 不支持的传输编码。 | 501 |
| `method_too_long` | 14 | 方法 token 过长，无法容纳最短请求行。 | 501 |

`make_http_protocol_error` 是一个按错误族重载的名字：凡能映射到响应的错误族都在其枚举旁边重载它（例如 [`http_request_body_failure`](#api-http-request-body-failure-h)、[`http1_chunk_decode_error`](#api-http1-chunked-body-h)、[`http1_body_decode_error`](#api-http1-message-body-h)、[`multipart_parse_error`](#api-http-multipart-h)、[`websocket_handshake_error`](#api-websocket-handshake-common-h) 等），各重载在其头中说明。

---

### 4.11 [`"ruvia/http_status.h"`](../ruvia-http/include/ruvia/http_status.h)
<a id="api-http-status-h"></a>

强类型 HTTP 状态码 `http_status_code`、稳定 RFC 注册名称常量 `namespace ruvia::http_status`、客户端接收状态 `http_received_status`、原因短语与可跟随重定向判定。

#### 4.11.1 `class http_status_code`

受检状态码：完整 `100..599` 扩展空间均可表示，任意整数无法流入协议 API。机制见 [`checked_integer`](#api-checked-integer-h)：

- 整数构造为 `explicit`，非法值抛 `std::invalid_argument("HTTP status code must be in 100..599")`；`try_from_value()`、`is_valid_value()` 不抛异常。三者都在原始整数域检查，不要预先窄化到 `std::uint16_t`。
- 不可默认构造。
- 分类谓词：`is_informational()`（`< 200`）、`is_successful()`（`200..299`）、`is_redirection()`（`300..399`）、`is_client_error()`（`400..499`）、`is_server_error()`（`>= 500`）、`is_error()`（`>= 400`）、`is_final()`（`>= 200`）。

#### 4.11.2 `namespace ruvia::http_status`

稳定的 RFC 分配名称只在此定义一次。未知扩展码与临时草案注册仍可经受检构造或 `try_from_value()` 使用，但不会把不稳定名称变成框架 API。全部常量（类型均为 `const http_status_code`）及 `http_reason_phrase()` 返回的短语：

| 常量 | 值 | 原因短语 |
| --- | --- | --- |
| `continue_` | 100 | Continue |
| `switching_protocols` | 101 | Switching Protocols |
| `processing` | 102 | Processing |
| `early_hints` | 103 | Early Hints |
| `ok` | 200 | OK |
| `created` | 201 | Created |
| `accepted` | 202 | Accepted |
| `non_authoritative_information` | 203 | Non-Authoritative Information |
| `no_content` | 204 | No Content |
| `reset_content` | 205 | Reset Content |
| `partial_content` | 206 | Partial Content |
| `multi_status` | 207 | Multi-Status |
| `already_reported` | 208 | Already Reported |
| `im_used` | 226 | IM Used |
| `multiple_choices` | 300 | Multiple Choices |
| `moved_permanently` | 301 | Moved Permanently |
| `found` | 302 | Found |
| `see_other` | 303 | See Other |
| `not_modified` | 304 | Not Modified |
| `use_proxy` | 305 | Use Proxy |
| `temporary_redirect` | 307 | Temporary Redirect |
| `permanent_redirect` | 308 | Permanent Redirect |
| `bad_request` | 400 | Bad Request |
| `unauthorized` | 401 | Unauthorized |
| `payment_required` | 402 | Payment Required |
| `forbidden` | 403 | Forbidden |
| `not_found` | 404 | Not Found |
| `method_not_allowed` | 405 | Method Not Allowed |
| `not_acceptable` | 406 | Not Acceptable |
| `proxy_authentication_required` | 407 | Proxy Authentication Required |
| `request_timeout` | 408 | Request Timeout |
| `conflict` | 409 | Conflict |
| `gone` | 410 | Gone |
| `length_required` | 411 | Length Required |
| `precondition_failed` | 412 | Precondition Failed |
| `content_too_large` | 413 | Content Too Large |
| `uri_too_long` | 414 | URI Too Long |
| `unsupported_media_type` | 415 | Unsupported Media Type |
| `range_not_satisfiable` | 416 | Range Not Satisfiable |
| `expectation_failed` | 417 | Expectation Failed |
| `misdirected_request` | 421 | Misdirected Request |
| `unprocessable_content` | 422 | Unprocessable Content |
| `locked` | 423 | Locked |
| `failed_dependency` | 424 | Failed Dependency |
| `too_early` | 425 | Too Early |
| `upgrade_required` | 426 | Upgrade Required |
| `precondition_required` | 428 | Precondition Required |
| `too_many_requests` | 429 | Too Many Requests |
| `request_header_fields_too_large` | 431 | Request Header Fields Too Large |
| `unavailable_for_legal_reasons` | 451 | Unavailable For Legal Reasons |
| `internal_server_error` | 500 | Internal Server Error |
| `not_implemented` | 501 | Not Implemented |
| `bad_gateway` | 502 | Bad Gateway |
| `service_unavailable` | 503 | Service Unavailable |
| `gateway_timeout` | 504 | Gateway Timeout |
| `http_version_not_supported` | 505 | HTTP Version Not Supported |
| `variant_also_negotiates` | 506 | Variant Also Negotiates |
| `insufficient_storage` | 507 | Insufficient Storage |
| `loop_detected` | 508 | Loop Detected |
| `not_extended` | 510 | Not Extended |
| `network_authentication_required` | 511 | Network Authentication Required |

#### 4.11.3 `class http_received_status`

客户端收到的状态码。RFC 9110 §15 规定 `100..599` 之外的三位数码对发送方非法，但接收方 SHOULD 按 5xx 处理该响应；因此收到 `000..099` 或 `600..999` 时 `status()` 为 `500`，`value()` 保留收到的原值；`100..599` 时两者一致。

| 成员 | 语义 |
| --- | --- |
| `try_from_value(value)` | 仅接受标准整数（[`standard_integer`](#api-checked-integer-h)，编译期拒绝 `bool` 与字符类型），在原始整数域检查 `0..999`（负数或更大返回 `std::nullopt`），再按上述规则构造。 |
| `try_parse(digits)` | 解析 HTTP/1 状态行的 `status-code = 3DIGIT` 或 HTTP/2 `:status` 值：恰好三个 ASCII 数字，不允许符号或空格；否则 `std::nullopt`。 |
| `http_received_status(integer_type)` | 本地严格整数构造（`explicit`）：约束同 `try_from_value(value)`，不在 `0..999` 时抛 `std::invalid_argument`。 |
| `http_received_status(std::string_view)` | 本地严格文本构造（`explicit`）：语法同 `try_parse(digits)`，非恰好三个 ASCII 数字时抛 `std::invalid_argument`。 |
| `http_received_status(http_status_code)` | 隐式构造，`status()` 与 `value()` 一致。 |
| `status()` | 处理该响应时采用的状态。 |
| `value()` | 收到的三位数码。 |
| `operator==` | 两个成员都相等时相等。 |

#### 4.11.4 自由函数

| 函数 | 语义 |
| --- | --- |
| `http_reason_phrase(status)` | RFC 9112 reason-phrase 是可选的 HTTP/1 展示文本，不是响应语义。`http_status` 中的稳定码返回上表的常规短语（静态存储）；临时、扩展与未分配的码返回空视图。 |
| `is_http_redirect_status(status)` | 客户端可跟随 `Location` 的重定向码：301、302、303、307、308（RFC 9110 §15.4.2–15.4.4、§15.4.8、§15.4.9）。 |

---

### 4.12 [`"ruvia/http_message.h"`](../ruvia-http/include/ruvia/http_message.h)
<a id="api-http-message-h"></a>

HTTP 消息控制数据的枚举：协议版本、scheme、请求目标形式与方法分类，以及按精确线上令牌判断的方法属性。

#### 4.12.1 枚举

协议版本是消息控制数据，不是借用的线上令牌：HTTP/1 在起始行携带它，HTTP/2 与 HTTP/3 由连接分帧确定。

| 成员 | 值 | 含义 |
| --- | --- | --- |
| `http_protocol_version::http10` | 0 | HTTP/1.0 |
| `http_protocol_version::http11` | 1 | HTTP/1.1 |
| `http_protocol_version::http2` | 2 | HTTP/2 |
| `http_protocol_version::http3` | 3 | HTTP/3 |
| `http_scheme::http` | 0 | `http` |
| `http_scheme::https` | 1 | `https` |
| `http_known_method::get` | 0 | `GET` |
| `http_known_method::post` | 1 | `POST` |
| `http_known_method::put` | 2 | `PUT` |
| `http_known_method::delete_` | 3 | `DELETE` |
| `http_known_method::patch` | 4 | `PATCH` |
| `http_known_method::head` | 5 | `HEAD` |
| `http_known_method::options` | 6 | `OPTIONS` |
| `http_known_method::connect` | 7 | `CONNECT` |
| `http_known_method::unknown` | 8 | 其他任何方法（含 `TRACE` 与扩展方法）。 |
| `http_request_target_form::origin` | 0 | HTTP/1 origin-form（`/path?query`）。 |
| `http_request_target_form::absolute` | 1 | HTTP/1 absolute-form（`http://host/path`）。 |
| `http_request_target_form::authority` | 2 | HTTP/1 authority-form（CONNECT `host:port`）。 |
| `http_request_target_form::asterisk` | 3 | HTTP/1 asterisk-form（`OPTIONS *`）。 |
| `http_request_target_form::http2` | 4 | HTTP/2 请求：目标组成部分由伪首部携带，而非单个 HTTP/1 request-target token。 |
| `http_request_target_form::http3` | 5 | HTTP/3 请求，同上。 |

HTTP 方法是可扩展、大小写敏感的令牌空间；`http_known_method` 只是框架固定的语义分类，从不作为线上值。

#### 4.12.2 自由函数

| 函数 | 语义 |
| --- | --- |
| `http_known_method_bit(method)` | 方法集合位掩码：`1 << 枚举值`；`unknown` 为 `0`。 |
| `classify_http_method(method)` | 按精确、大小写敏感的令牌分类；不匹配任何固定成员时返回 `unknown`（不校验令牌语法）。 |
| `known_http_method_token(method)` | 固定成员的规范令牌（静态存储）；`unknown` 返回空视图。 |
| `is_valid_http_method_token(method)` | 是否为非空 RFC 9110 `token`。 |
| `is_http_method_safe(method)` | 安全方法：`GET`、`HEAD`、`OPTIONS`、`TRACE`（RFC 9110 §9.2.1）以及 `QUERY`（[RFC 10008 §2](https://www.rfc-editor.org/rfc/rfc10008.html#section-2)）。 |
| `is_http_method_idempotent(method)` | 幂等方法：安全方法加 `PUT`、`DELETE`（RFC 9110 §9.2.2）。`TRACE` 和 `QUERY` 按原始 token 识别，不属于固定枚举；其他未识别方法保守地既不安全也不幂等。 |

---

### 4.13 [`"ruvia/http_content_length.h"`](../ruvia-http/include/ruvia/http_content_length.h)
<a id="api-http-content-length-h"></a>

出站 `Content-Length` 与范围尺寸的受检整数，以及接收方 `Content-Length` 字段值解析的唯一规则（所有协议版本共用）。

#### 4.13.1 `class http_content_length` 与解析函数

`http_content_length`（机制见 [`checked_integer`](#api-checked-integer-h)）：

- 值域 `0..UINT64_MAX`，在窄化前检查，负数不会回绕成巨大的有限长度；非法值抛 `std::invalid_argument("HTTP Content-Length must be in 0..18446744073709551615")`，无异常探测用 `try_from_value()`。
- 整数到 `http_content_length` 隐式转换，非负整数可直接填入；不接受浮点与枚举，不要预先转成无符号数；用 `value()` 解包。默认构造为 `0`。
- 出站长度与范围尺寸统一使用它，例如 [`http_request_content_plan::known_length()` / `streaming()`](#api-http-request-content-plan-h)（可选位置保留 `std::optional`）、[`resolve_http_byte_range_set()`](#api-http-range-h)、[`http_selected_representation_metadata::length_`](#api-http-representation-h)、[`http_response::content_range_unsatisfied()` 等](#api-http-response-h)。已解析或已计算的协议长度仍以 `std::uint64_t` 返回。

`parse_http_content_length(field_value)`：解析接收到的 `Content-Length` 字段值（RFC 9110 §8.6）。合并重复字段行后可能是逗号分隔的十进制长度列表，所有成员必须一致；空成员、非数字、溢出或不一致的长度返回 `std::nullopt`，否则返回该长度。

---

### 4.14 [`"ruvia/http_field_section_budget.h"`](../ruvia-http/include/ruvia/http_field_section_budget.h)
<a id="api-http-field-section-budget-h"></a>

HTTP 字段区段（头与 Trailer、请求与响应、接收与生成）的唯一字节与行数计费规则。

#### 4.14.1 常量、`class http_field_section_budget` 与自由函数

规则：区段必须容纳于 [`max_http_header_bytes`](#api-http-protocol-h)（64 KiB），每个字段计 `name.size() + value.size() + http_field_line_overhead` 字节（与接收时的可选空白无关），且最多 [`max_http_header_fields`](#api-http-protocol-h)（256）个字段。HTTP/2 头列表是有意的例外：按 RFC 9113 §6.5.2 `SETTINGS_MAX_HEADER_LIST_SIZE` 的计法（名称、值加每字段 32 字节，含伪字段）对同一上限计费。该规则覆盖请求 Trailer 收集、解析后的请求构造、客户端请求写出、响应头与 Trailer 输出以及 WebSocket 握手。

| 符号 | 语义 |
| --- | --- |
| `http_field_line_overhead` | `4`：字段在名称与值之外的开销，即规范化 HTTP/1 字段行 `name: value\r\n` 中的 `": "` 与 CRLF。 |
| 默认构造（隐式） | 已计 0 字节、0 字段。 |
| `add(bytes_value)` | 计入固定头部字节（起始行、结尾空行等），不计字段数。超出字节上限返回 `false`。 |
| `add_field(name_bytes, value_bytes)` / `add_field(name, value)` | 计入一个字段；字段数已达上限或字节超限（含溢出）返回 `false`。 |
| `http_trailer_section_budget()` | Trailer 区段在第一个字段之前的预算：与头部一样预先计入结尾空行（2 字节），因此写出方生成的每个区段也满足解码器对完整编码区段的上限。 |

失败的计费不改变预算，调用方可选择丢弃该字段或拒绝整个区段。

---

### 4.15 [`"ruvia/http_date.h"`](../ruvia-http/include/ruvia/http_date.h)
<a id="api-http-date-h"></a>

HTTP-date 的格式化与解析，用于 `Date`、`Expires`、`Last-Modified`、`If-Modified-Since` 等字段。

#### 4.15.1 常量与自由函数

| 符号 | 语义 |
| --- | --- |
| `http_imf_fixdate_size` | `29`：IMF-fixdate 的线上宽度，例如 `Sun, 06 Nov 1994 08:49:37 GMT`。 |
| `format_http_date(value)` | 把 UTC 时间戳格式化为 IMF-fixdate（RFC 9110 §5.6.7）；返回恰好 29 字节且不含结尾 NUL 的定长数组。发送端年份限 `1900..9999`，超界返回 `std::nullopt`；不依赖 C 运行库的时区设置。 |
| `parse_http_date(value, rfc850_reference)` | 解析 IMF-fixdate、RFC 850 与 asctime（RFC 9110 §5.6.7、RFC 5322 §3.3）。接收时三种格式的个位日均可补零或不补齐，不接受折行。asctime 的星期缩写、月、日、时刻和年份之间可用一个或多个空格或制表符。另两种格式还接受 `UT`、`UTC`、`+0000`、`-0000`，并兼容带冒号的零偏移 `+00:00`、`-00:00`。命名时区可紧跟时刻，数字时区前须有空格或制表符（RFC 5322 §4.3、勘误 6639）。星期可用缩写或全名；逗号前后允许零个或多个空格或制表符，年份与时刻之间至少需要一个。转发的邮件日期使用四位年份、空白分隔和明确的零时区时，可省略星期和逗号，也可省略秒（按 `00` 解析），例如 `6 Nov 1994 08:49 +0000`。两位年份只接受连字符分隔；四位年份的月份两侧可各用一个连字符，或各用一个以上空格或制表符，不可混用连字符与空白。发送仅用补零的 IMF-fixdate 和 `GMT`。年份不得早于 1900，若提供星期则须与日期一致，`23:59:60` 须对应已公布的 UTC 正闰秒（与下文 RFC 3339 共用闰秒表），返回次日零点的 POSIX 时间戳。RFC 850 的两位年份需要调用方提供 `rfc850_reference`，以未来 50 年为界确定世纪，再校验该年的日期和星期。若选定 2100 年，`29-Feb-00` 无效，不回退到 2000 年。默认不提供基准时拒绝 RFC 850 输入，不读取系统时钟。日期无效或超出 `time_t` 范围返回 `std::nullopt`。 |
| `enum class rfc3339_subsecond_precision : std::uint8_t` | `seconds`（0 位）、`milliseconds`（3 位）、`microseconds`（6 位）。 |
| `rfc3339_utc_max_size` | `27`：4 位年份微秒精度 RFC 3339 UTC 时间戳（`YYYY-MM-DDTHH:MM:SS.ffffffZ`）的最大线上字节宽度。 |
| `parse_rfc3339_utc(std::string_view)` | 解析 RFC 3339 日期时间（UTC `Z`/`z` 或 `±HH:MM` 偏移），向下截断至 `std::chrono::sys_time<std::chrono::microseconds>`，非法返回 `std::nullopt`。秒值 `60` 按偏移换算后须对应[已公布的正闰秒](https://hpiers.obspm.fr/iers/bul/bulc/Leap_Second.dat)（内置至 IERS 公告 C 72，[RFC 3339 §5.7](https://www.rfc-editor.org/rfc/rfc3339.html#section-5.7)）。`sys_time` 无法表示闰秒，整个闰秒按 `utc_clock::to_sys` 规则映射到次日 UTC 零点前的最后一微秒。 |
| `format_rfc3339_utc_to(tp, std::span<char, rfc3339_utc_max_size>, precision)` / `format_rfc3339_utc(tp, precision)` | 无分配或拥有式格式化年份 `0000..9999` 的 UTC 时间戳（含从更粗粒度 `sys_time<duration_type>` 重载转换前的源域范围校验）；越界或精度非法返回 `std::nullopt`。 |
| `civil_date_wire_size` / `try_parse_civil_date(text)` | 精确解析 10 字节 `YYYY-MM-DD` 公历日期（年份 `0000..9999`，按该年公历校验月份与天数）；非法返回 `std::nullopt`。 |

---

### 4.16 [`"ruvia/byte_view.h"`](../ruvia-http/include/ruvia/byte_view.h)
<a id="api-byte-view-h"></a>

二进制字节视图的统一基元、显式零拷贝转换（不解码、不校验字符集）以及 [`RUVIA_LIFETIMEBOUND`](#api-byte-view-h) 属性宏。

- **寿命边界属性 `RUVIA_LIFETIMEBOUND`**：标注于返回借用视图/指针/引用的访问器及其右值删除配套重载，约束借用期不超出宿主存活期；若用户预定义了该宏则保留用户定义。

| 声明 | 契约 |
| --- | --- |
| `byte_view` / `mutable_byte_view` | 全栈统一的只读（`std::span<const std::byte>`）与可写（`std::span<std::byte>`）二进制字节视图 |
| `as_bytes(std::string_view)` | 字符视图零拷贝转 `byte_view`；临时拥有型 `char` 连续容器与 `std::initializer_list<char>` 重载 `= delete` |
| `as_bytes(std::span<const std::uint8_t>)` / `as_bytes(std::span<byte_type>)` | `std::uint8_t`（以及当 `std::uint8_t` 与 `unsigned char` 为不同类型时的 `unsigned char` / `const unsigned char`）切片零拷贝转 `byte_view`；对应临时拥有型容器与 `std::initializer_list` 重载 `= delete` |
| `as_mutable_bytes(std::span<char>)` / `as_mutable_bytes(std::span<std::uint8_t>)` | 可写 `char` 或 `std::uint8_t` 切片零拷贝转 `mutable_byte_view` |
| `as_chars(byte_view)` | 字节视图零拷贝转 `std::string_view`；临时拥有型 `std::byte` 连续容器与 `std::initializer_list<std::byte>` 重载 `= delete` |

---

### 4.17 [`"ruvia/outbound_bytes.h"`](../ruvia-http/include/ruvia/outbound_bytes.h)
<a id="api-outbound-bytes-h"></a>

出站写操作（响应构建器、流式写出、WebSocket 发送、测试请求等）使用 `outbound_bytes` 统一持有字节：借用输入在构造期复制一次，精确右值容器和共享不可变缓冲区以 O(1) 接管。

#### 4.17.1 `class shared_bytes`

`shared_bytes` 持有不可变字节区间。复制、赋值与 `slice()` 共享原存储，不复制正文；移动后源为空。`text()` 与 `bytes()` 仅借用该区间，需跨所有者寿命保存时应复制 `shared_bytes` 本身。`offset`、`count` 和 `size` 均以字节计，`slice()` 的偏移相对于当前区间。允许零长度（含末尾空区间）；区间越界抛 `std::invalid_argument`。

即使长度为零，传入的 `shared_ptr` 也必须有控制块且 `get()` 非空，否则抛 `std::invalid_argument`。可用别名 `shared_ptr<const std::byte[]>` 引用自定义缓存中的连续字节；数组不携带长度，调用方须确保从 `get()` 起至少有 `size` 个可读字节。所有共享入口均要求底层存储随所有者保活，且在最后一个使用者释放前不得通过其他别名修改或迁移这些字节。

```cpp
auto cache = std::make_shared<const std::string>("prefix:body");
ruvia::shared_bytes payload(cache, 7, 4);
ruvia::http_response response;
response.body(payload);             // 普通字节正文，共享 "body"
auto tail = payload.slice(1, 3);   // 共享 "ody"
```

这里的零拷贝指接管或切分时不复制正文；编码、协议分帧及传输仍可能复制字节。

#### 4.17.2 `class outbound_bytes`

| 声明 | 契约 |
| --- | --- |
| 默认构造、拷贝/移动与 `nullptr` | 默认构造为空 `std::string`（零堆分配）；禁拷贝（拷贝构造/赋值 `= delete`），移动构造与移动赋值均为 `noexcept`；`outbound_bytes(std::nullptr_t) = delete` 编译期拒绝无类型 `nullptr` 字面量。 |
| 零拷贝右值接管构造 | 精确右值 `std::string&&`、`std::vector<std::byte>&&`，以及同时可转 `std::string_view` 并暴露非 `const` 右值 `take_text() -> std::string`（或兼容 `take_string() -> std::string`，两者皆有时优先 `take_text()`）、或可转 `byte_view` 并暴露非 `const` 右值 `take_bytes() -> std::vector<std::byte>` 的右值来源均以 O(1) 零拷贝接管底层缓冲；异常规格继承实际选用的提取器。 |
| 共享不可变字节 | 隐式接管 `shared_bytes`、`std::shared_ptr<const std::string>` 或 `std::shared_ptr<const std::vector<std::byte>>`；所有者校验同 `shared_bytes`。`shared() const&` 借用当前共享区间；非共享负载返回 `nullptr`。 |
| 借用复制构造 | 其余可转 `std::string_view` 或 `byte_view` 的来源在构造期复制一次为自有 `std::string` 存储（可能抛 `std::bad_alloc`），调用方缓冲可在构造返回后立即释放；带类型的空 `const char*` / `char*` 安全规整为空负载（零分配，不触发 `strlen(nullptr)`）。 |
| `size()` / `empty()` / `text() const&` / `bytes() const&` | 左值只读查询与视图借用（右值 `text() const&&` 与 `bytes() const&&` 均为 `= delete`）。 |
| `take_text() &&` / `take_bytes() &&` | 右值提取独占的 `std::string` 或 `std::vector<std::byte>`（左值重载 `= delete`）。底层恰好独占请求的表示时 O(1) 移出；从共享区间或不同表示提取时复制字节，成功后释放原负载，分配失败则原负载不变。提取成功或对象被移动后，源为空，仍可安全观察、再次提取或重赋值。 |

## 5. 首部与请求模型

### 5.1 [`"ruvia/http_field_syntax.h"`](../ruvia-http/include/ruvia/http_field_syntax.h)
<a id="api-http-field-syntax-h"></a>

HTTP 字段行语法（RFC 9110 §5）的唯一所有者：token / field-content 字节类、规范化名称与值谓词、引号感知的列表与参数遍历、RFC 9110 §5.6.4 quoted-string 游标与 RFC 9110 §7.8 `Upgrade` 协议词法解析（不含 `<vector>`、`<variant>`、`<memory>`、`<ranges>` 依赖）。

#### 5.1.1 字段字节类与名称 / 值谓词

| 符号 | 语义 |
| --- | --- |
| `is_http_ows_char(c)` | OWS / BWS 字节：仅 SP 与 HTAB（RFC 9110 §5.6.3）。 |
| `http_trim_ows(text)` | 只去除两端 SP / HTAB；结果借用调用方输入（`borrowed_text` 拒绝临时拥有型字符串，见 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)）。 |
| `http_token_char_table` | 256 项 token 字节表：`0-9`、`A-Z`、`a-z` 与 ``!#$%&'*+-.^_`\|~``。 |
| `http_field_value_char_table` | 256 项 field-content 字节表：HTAB、`0x20`–`0x7E`、obs-text `0x80`–`0xFF`；CR、LF、NUL、其他控制字节与 DEL 排除。 |
| `is_http_token_char(c)` / `is_http_field_value_char(c)` | 对上述两表的单字节查表。 |
| `http_token_prefix_size(value)` | 返回第一个非 token 字节的下标；全部为 token 时返回 `value.size()`。 |
| `is_valid_http_token68(value)` | RFC 9110 §11.2（也即 RFC 6750 §2.1 的 `b64token`）：至少一个 ASCII 字母、数字或 `-._~+/`，其后可有任意个 `=`。只检查语法，不解码或要求特定 Base64 填充长度。 |
| `is_valid_http_field_value_bytes(value)` | 只检查字节集合（全部为 field-content 字节）；不检查首尾 OWS。空值为 `true`。 |
| `is_valid_http_header_name(name)` | `field-name = token`：非空且全部为 token 字节。 |
| `is_valid_http_header_value(value)` | 规范化字段值：field-content 字节且首尾不是 SP / HTAB；空值合法。接受字段行 OWS 的线格式解析器须先裁剪 OWS 再调用此谓词。 |
| `is_valid_http_response_field(name, value)` | 见下文。 |

`is_valid_http_response_field(name, value)` 校验单个出站响应字段，返回 `bool`、`noexcept`、不分配内存：检查名称 token 与规范化值语法，并复用响应发送方对 `Content-Type`、`Content-Disposition`、`Content-Encoding`、`Content-Language`、`Content-Range`、`Trailer`、`ETag`、`Allow`、`Accept-Ranges`、`Vary`、`Accept`、`Accept-Encoding`、`Accept-Patch`、`Accept-Query`、`Cache-Control`、`Date`、`Last-Modified`、`Expires`、`Age`、`Retry-After`、`Server`、`Location`、`Content-Location`、`Link`、`Via`、`Authentication-Info`、`Proxy-Authentication-Info`、`Alt-Svc`、`Capsule-Protocol`、`Priority`、`CDN-Cache-Control` 及 RFC 9530 摘要与偏好字段的语义校验。新生成的响应拒绝已知请求专用字段，例如 `Host`、`Expect`、`TE`、`User-Agent`、`Cookie`、`Authorization`、`Origin`、CORS 请求字段、`Range` 及 `If-` 条件字段（[RFC 9110 §2.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-2.2)）。这不是请求托管字段黑名单：`Connection`、`Upgrade` 和 `Content-Length` 也可有响应语义。此谓词不用于接收方校验，也不替代响应写出入口的版本相关连接 / 分帧检查、重复字段检查、跨行认证质询校验与完整消息约束；应用禁改首部政策由调用方保留。返回 `true` 不表示该字段在任意响应上下文中都可发送。请求侧对应谓词见 [`is_valid_http_request_application_field`](#api-http-request-h)。

#### 5.1.2 引号感知的列表与参数遍历

| 符号 | 语义 |
| --- | --- |
| `http_find_unquoted_delimiter(value, start, delimiter)` | 返回 `start` 及其后第一个位于 RFC 9110 §5.6.4 quoted-string 之外的 `delimiter` 下标；没有时返回 `value.size()`（`start >= value.size()` 时同样返回 `value.size()`）。引号状态从 `value` 开头扫描；quoted-pair（如 `\"`）不结束字符串。这是唯一的引号感知分隔符扫描，下面所有遍历器均基于它。 |
| `http_visit_comma_separated_quoted_field_items(value, visitor)` | 按逗号切分字段成员，引号内（含转义引号）的逗号视为数据。每个成员先裁剪 OWS 再以 `std::string_view` 传给 `visitor`；空成员也会报告（对分帧敏感的调用方可据此拒绝）。`visitor` 返回 `false` 时停止遍历。视图借用输入字段。 |
| `http_visit_semicolon_parameters_quoted_field(value, visitor)` | 按分号切分参数，引号内分号视为数据；每段裁剪 OWS 后按第一个 `=` 拆分，名称与值再各自裁剪 OWS，以 `visitor(name, value)` 调用；无 `=` 的段被跳过。值保留引号。`visitor` 返回 `false` 时停止。不得用于 `Cookie`：RFC 10025 中 `"` 不转义分号（Cookie 解析见 [`"ruvia/http_cookie.h"`](#api-http-cookie-h)）。视图借用输入。 |
| `http_trim_quoted_field_value(text)` | 若两端恰为一对 DQUOTE 则去除，不反转义 quoted-pair；结果借用输入。 |
| `http_all_parameters(value, predicate)` | 引号感知地遍历字段值首段之后的全部 `;` 分隔参数（每段裁剪 OWS）；全部满足 `predicate` 时返回 `true`。 |
| `http_quoted_string_cursor` | 无分配的 quoted-string 读取器。输入须以开引号开始，否则构造即进入失败态。`next(out)` 每次校验并解码一个内容字节（qdtext 或 quoted-pair 的被转义字节，须为 HTAB、SP、VCHAR 或 obs-text），成功时写入 `out` 并返回 `true`；遇闭引号或畸形输入（缺闭引号、`\` 位于末尾、非法字节）返回 `false`。`closed()` 区分两种结束：`true` 表示正常遇到闭引号。`consumed()` 为已读取字节数（含两侧引号）。闭引号之后的字节永不读取。 |
| `http_quoted_string_size(input)` | `input` 开头的完整 quoted-string 的字节长度（含引号）；开头不是合法 quoted-string 时为 `0`。 |
| `is_http_quoted_string(value)` / `is_http_token_or_quoted_string(value)` | `value` 整体恰为一个合法 quoted-string，或非空 token / quoted-string 时为 `true`。 |
| `http_field_name_list` | 无分配迭代逗号分隔的字段名列表（如 `Connection`、`Trailer`、`Vary` 的名称列表）。成员裁剪 OWS，空成员（包括整个列表为空）被忽略；返回的视图借用输入。反复调用 `next()` 直至返回 `std::nullopt`，再用 `valid()` 区分正常结束（`true`）与遇到非 token 成员（`false`）；未排空前 `valid()` 为 `false`。此类按普通逗号切分，不感知引号（字段名列表不含 quoted-string）。 |
| `http_visit_list_members(value, role, visitor)` / `http_visit_token_list(value, role, visitor)` | RFC 9110 §5.6.1 角色感知列表遍历：`sender` 遇到空成员立即报告 `malformed`，`recipient` 忽略空成员；非空成员交 `visitor` 返回 `http_field_list_parse_status`（`http_visit_token_list` 先校验 token 语法，再将 `visitor` 返回 `false` 映射为 `rejected`）。 |
| `http_find_header_token(value, predicate)` | 返回首个被 `predicate` 接受的非空列表成员（引号成员不切分），无匹配返回空视图；结果借用 `value`。 |
| `http_upgrade_protocol` / `http_parse_upgrade_protocol` / `http_upgrade_protocol_equals` / `http_upgrade_protocols` | RFC 9110 §7.8 `Upgrade` 协议词法项（`protocol-name ["/" protocol-version]`）解析、比较（名称大小写不敏感、版本精确匹配）与跨行增量状态机（1 字节平凡可复制，区分未出现、仅出现空列表与已解析出至少一个协议）。 |

- **内部借用**：从列表选出的成员及参数前的 token 均借用原字段文本，返回视图通过 `RUVIA_LIFETIMEBOUND` 标注这一依赖。

### 5.2 [`"ruvia/http_header.h"`](../ruvia-http/include/ruvia/http_header.h)
<a id="api-http-header-h"></a>

核心 HTTP 首部值类型与单块字段容器：拥有型字段 `http_header`、借用型字段视图 `http_header_view`、`borrowed_http_headers`、`http_unique_field_lookup` 与连续单块拥有型字段容器 `http_header_block`（不含 `<variant>`、`<ranges>` 依赖，也不聚合包含 `http_field_syntax.h` 或 `http_header_views.h`）。

#### 5.2.1 `class http_header`、`class http_header_view` 与别名

`http_header` 是协议解析器与事件返回的拥有型字段，同一类型同时表示请求 / 响应的初始字段与 Trailer。

| 成员 | 语义 |
| --- | --- |
| `http_header(name, value)` | 把名称与值复制进一次分配的连续存储（两者皆空时不分配）。不校验语法。`name.size() + value.size()` 溢出 `size_t` 时抛 `std::length_error`；分配失败抛 `std::bad_alloc`。 |
| 拷贝构造 / 拷贝赋值 | 拥有型对象复制字段存储；库内部的静态借用型对象拷贝后仍借用原文。拷贝赋值先完整构造副本再交换，失败时目标保持原值。 |
| 移动构造 / 移动赋值 | 转移存储、不分配；源对象变为空（名称与值均为空视图）。移动赋值先提交新字段状态，再释放旧存储。 |
| `with_lowercase_name(name, value)` | 与构造函数相同（一次分配），并在复制时把名称 ASCII 小写化；用于需要规范化字段名的拥有型边界。异常同构造函数。 |
| `name()` / `value()` | 借用本对象存储的视图，有效至对象被修改、移动或销毁。右值重载 `= delete`：禁止从临时 `http_header` 取得会立即悬垂的视图。 |

`http_header_view` 是非拥有型字段视图，按值保存两个 `std::string_view`。构造函数通过 [`borrowed_text`](#api-borrowed-text-h) 接收 `name` 与 `value`：在编译期拒绝任何临时拥有型字符串（如 `std::string` 右值），并把带类型的空 `const char*` 安全归一化为空视图（无未定义行为）；字符串字面量、`std::string_view` 与拥有型字符串左值可正常构造。视图不校验内容。

| 别名 | 语义 |
| --- | --- |
| `borrowed_http_headers` | 零拷贝首部视图 span，供请求头描述、响应、握手与客户端选项结构体持有。与 `borrowed_text` 相同，接受借用 span 和连续拥有型容器左值，拒绝临时拥有型容器（`std::vector`、`std::array`）与 `std::initializer_list`，因为其底层存储会在结构体被消费前到期。大小与 `std::span<const http_header_view>` 相同。借用规则见 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)。 |
| `http_unique_field_lookup` | HTTP 字段查找所用实例 `unique_lookup<std::string_view>`；模板与 `unique_lookup_status` 定义见 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)。 |

#### 5.2.2 `class http_header_block`

`response_headers` 是同一紧凑容器的响应头名称。`forward(name, value)` 仅用于原样转发，`append(name, value)` 新增生成行，`set(name, value)` 在首个匹配位置替换全部同名行，`erase(name)` 删除全部同名行，`replace_at(index, name, value)` 只改指定行并改为生成来源。名称按 ASCII 大小写不敏感匹配，索引从零开始。修改后重新取得视图。

`http_header_view::forward`、`http_header::forward` 显式创建转发行；`forwarded()` 读取来源，`append(view)` 和 `http_header(view)` 保留来源。来源不改变字段文本相等性。构造容器不代表已经通过 HTTP 校验。转发仍检查名称、字节、逐跳字段和消息约束；`Expires: @`、历史 Cookie 日期与 `Max-Age=0` 可原样保留，不等于允许生成这些值。改写 Cookie 用 `parse_set_cookie` 后的 `rewrite`，成功再 `replace_at`。见 RFC 9110 §5.3、RFC 9111 §5.3、RFC 10025 §3.2。

已解码字段行的连续单块 arena 拥有者（用于响应头、`http_request_trailers`、流消息结束 trailer 与推送请求，避免逐行堆分配），满足 [`http_header_field_range`](#api-http-header-views-h)：`const_iterator` 满足随机访问迭代器概念，解引用按值返回借用内部 arena 的 `http_header_view`（`operator->()` 返回内联 `arrow_proxy`），所有借用访问器与迭代器均删除右值重载。前置条件：`operator[](index)` 要求 `index < size()`，`front()` 与 `back()` 要求 `!empty()`（越界为未定义行为）。`heap_bytes()` 计量索引与非内联字节存储的已分配容量；`erase_if` 原地紧凑保留未删除的行，顺序不变，既有视图失效，容量不变。`append` / `append_lowercase` 在单块存储内紧凑追加字段（先增长索引和存储再提交偏移，累计文本或容量超出可寻址上限抛 `std::length_error`，分配失败抛 `std::bad_alloc` 且保持原块不变），`find` / `find_unique` 复用 [5.3.3](#api-http-header-views-h) 首行/三态唯一查找语义。

### 5.3 [`"ruvia/http_header_views.h"`](../ruvia-http/include/ruvia/http_header_views.h)
<a id="api-http-header-views-h"></a>

首部集合概念、类型擦除只读首部参数 `http_header_range_view`、接收字段“首行”与“三态唯一”查找（`find_first_http_header` / `find_unique_http_header`）与可变首部参数 `editable_http_headers`。`http_response`、`http_response_headers` 仅为前置声明，定义见 [`"ruvia/http_response.h"`](#api-http-response-h) 与 [`"ruvia/http_response_headers.h"`](#api-http-response-headers-h)。

#### 5.3.1 字段集合概念

| 符号 | 语义 |
| --- | --- |
| `http_header_field` | `name()` 与 `value()` 均可转换为 `std::string_view`，且字段文本必须在访问器返回后仍有效；编译期拒绝返回临时 `std::basic_string`。 |
| `http_header_field_range` | 元素满足 `http_header_field` 的有大小前向范围。迭代器按值产出字段时，`name()` 和 `value()` 必须能在右值上调用，且返回不依赖临时字段对象寿命的文本。 |
| `http_header_field_message` | 本身不是字段范围、但通过 `headers()` 返回字段范围左值引用或借用范围的消息（如 `http_request`、`http_response`、`http_client_response_head`）。拒绝按值返回拥有型容器的消息，即使消息本身是左值。 |
| `http_header_field_source` | 可读取字段的一切来源：字段范围、上述消息，或已绑定的 `http_header_range_view`。 |
| `http_borrowed_header_source` | 允许返回借用字段视图逃逸出当前调用的首部来源概念：要求满足 `http_header_field_source`，且为左值（拥有型容器或消息）、本身满足 `std::ranges::borrowed_range` 的字段范围（含临时 `std::span`、`borrowed_http_headers`、`http_header_range_view`），或按原值类别调用 `headers()` 返回 `borrowed_range` 的消息；编译期拒绝临时拥有型字段容器与消息（供 `find_unique_http_header`、`find_first_http_header`、[`parse_http_connection_nominated_fields`](#api-http-proxy-forwarding-h)、[`select_http_representation_headers`](#api-http-representation-h) 共用）。 |

自定义字段适配器用于 `http_header_range_view` 时，其范围访问、迭代和字段文本访问不得抛异常；视图不会捕获用户回调的异常。

#### 5.3.2 `class http_header_range_view`

读取首部的函数可用 `const http_header_range_view&` 接受字段范围或消息。临时拥有型容器只可在同一完整表达式内消费。视图不可复制或移动，但返回时的直接构造仍可能产生悬垂借用；构造参数以 `RUVIA_LIFETIMEBOUND` 标注对消息或源容器的依赖。连续借用范围（如 `std::span`）只提供底层数据指针，包装对象可先销毁。视图满足 `std::ranges::borrowed_range`：迭代器不依赖包装对象，但不延长底层字段存储的寿命。

| 成员 | 语义 |
| --- | --- |
| 默认构造 | 空视图（`size() == 0`）。 |
| 范围构造 / 消息构造 | 连续范围直接借用数据；非连续范围借用容器并内联保存迭代游标（迭代器须可平凡复制且不超过四个指针大小）。消息返回非连续范围时必须返回左值引用。不复制字段或文本。 |
| `size()` / `empty()` | 字段行数 / 是否为空。 |
| `operator[](index)` | 返回第 `index` 行，前置条件 `index < size()`；连续范围常数时间，前向范围从起点推进。 |
| `iterator` | 按值产出借用 `http_header_view`，副本独立推进；全范围遍历始终线性且零分配。 |
| `accessor_type` | 元素访问函数指针类型，仅为迭代器构造签名所需。 |

#### 5.3.3 接收字段查找

两者都以公开概念 [`http_borrowed_header_source`](#api-http-header-views-h) 约束首部来源，按 `http_ascii_equals_ignore_case` 匹配字段名（消息自动经 `headers()` 转发），不复制值；返回的视图借用来源的字段存储，而非 `fields` 包装对象。

- `find_unique_http_header`：三态查找，在第二次出现处停止扫描并返回 `repeated`。
- `find_first_http_header`：返回第一条匹配字段行的值，无匹配时为 `std::nullopt`。

| 来源 | 接受性与寿命 |
| --- | --- |
| 拥有型字段容器 / 消息左值（含 `const` 左值） | 接受；字段存储必须覆盖返回视图的使用期。 |
| 临时 `std::span`、`borrowed_http_headers`、`http_header_range_view` | 接受；均为借用范围，包装对象销毁不影响迭代器或返回视图，底层 owner 仍须存活。 |
| 临时消息或 `editable_http_headers`，其按原值类别调用的 `headers()` 返回 `std::ranges::borrowed_range` | 接受；返回字段仍借用 `headers()` 所指存储，该存储必须覆盖结果使用期。 |
| 临时拥有型字段容器 / 消息（含 `std::move(owner)`，且不满足上述借用条件） | 约束不满足，编译期拒绝；没有可退回 `const source_type&` 的宽松重载。 |

```cpp
std::vector<ruvia::http_header> fields;  // owner 必须覆盖查找结果的使用期
auto unique = ruvia::find_unique_http_header(fields, "Content-Type");
auto first = ruvia::find_first_http_header(std::span<const ruvia::http_header>(fields), "Content-Type");
auto via_view = ruvia::find_first_http_header(ruvia::http_header_range_view(fields), "Content-Type");

struct borrowed_message final {
    std::span<const ruvia::http_header> fields_;
    auto headers() const noexcept { return fields_; }
};
auto via_message = ruvia::find_unique_http_header(borrowed_message{fields}, "Content-Type");
// ruvia::find_first_http_header(std::move(fields), "Content-Type");  // 编译期拒绝
// ruvia::find_unique_http_header(std::vector<ruvia::http_header>{}, "Content-Type");  // 编译期拒绝
```

这些调用均保留零拷贝：需要在底层字段失效后保存结果时，由调用方显式复制文本；不要通过构造 span 或类型擦除视图绕过 owner 寿命。

接收字段单值查找统一规则：

- 接收侧单值 getter 遇重复字段一律取第一行（与 `http::HeaderMap::get`、Pingora `get_header`、Go `Header.Get` 一致）：`find_first_http_header`、[`http_request::header` / `cookie`](#api-http-request-h)、[`http_request_trailers::field`](#api-http-request-h)、[`http_client_response_head::header`](#api-http-client-response-head-h)。
- 不得择一的字段（`Location`、`Content-Type`、会话 ID 等）改用三态查找：`find_unique_http_header`、[`http_request::unique_header`](#api-http-request-h)、[`http_client_response_head::unique_header`](#api-http-client-response-head-h)。三者均返回 `http_unique_field_lookup`，仅 `found` 时 `value_` 有意义。
- [`http_request::last_raw_query_value`](#api-http-request-h) 取最后一个同名查询参数，不属此规则。
- `ruvia-web` 中遵循同一规则的访问器见 [ruvia-web](ruvia-web.md)。

#### 5.3.4 `class editable_http_headers`

唯一的可变首部参数：改写字段的函数只需声明一次 `editable_http_headers` 形参，即可接受 `std::vector<http_header>`、`http_response_headers` 或 `http_response` 左值（隐式转换，不接受右值；不绑定无法保证原子回滚的任意自定义容器）。容器借用至接收该参数的调用返回。目标为响应首部块或响应时沿用其字段规则：名称与值经校验，被拒绝时抛 `std::invalid_argument`（规则见 [`"ruvia/http_response_headers.h"`](#api-http-response-headers-h)）；`std::vector<http_header>` 目标不校验。下列每项操作（包括 `transact` 多步写入）均具备强异常安全保证：要么完整生效、要么容器保持原状；删除操作不会失败。

| 成员 | 语义 |
| --- | --- |
| `headers()` | 当前字段行的只读视图；之后任何修改都会使其失效。 |
| `remove(name)` | 删除所有名称（不区分大小写）为 `name` 的行；对响应目标，任何字段都不可能携带的名称（非 token 等）不删除任何内容。`name` 可借用本容器自身某一行。 |
| `remove_if(matches)` | 删除名称满足不抛异常谓词 `matches(field_name)`（支持有状态闭包、`function_ref` 与函数指针）的所有行。 |
| `set(name, value)` | 保证 `name` 恰好剩一行：替换第一条既有行并删除其后的同名行，无既有行时追加。`name` / `value` 可借用被替换的行（新字段先构造）。 |
| `append(name, value)` | 再追加一行，保留既有同名行。 |
| `transact(edit, additional_fields = 0)` | 以一个原子首部事务执行多次写入：`std::vector<http_header>`、`http_response_headers` 与 `http_response` 三类目标全部在预留了 `additional_fields` 行余量的暂存候选副本上执行 `edit`，仅在 `edit` 正常返回后通过 `noexcept` 交换或 `commit_headers` 发布；中途抛出任何异常均保持原目标不变并原样传播异常。 |

### 5.4 [`"ruvia/http_request_head_view.h"`](../ruvia-http/include/ruvia/http_request_head_view.h)
<a id="api-http-request-head-view-h"></a>

待发送请求头的唯一借用描述 `http_request_head_view`，以及字段来源与请求头种类枚举；HTTP/1、HTTP/2、HTTP/3 的请求写出 / 提交入口与 CONNECT-UDP 校验器都消费它。

#### 5.4.1 枚举

出站请求期望枚举 [`http_client_request_expectation`](#api-http-request-expectation-h)（`none` / `continue_`）由本头公开包含的 [`"ruvia/http_request_expectation.h"`](#api-http-request-expectation-h) 定义（见 5.4.1）。

`http_request_field_source`：区分转发收到的字段与新生成字段（RFC 9110 §2.2）。

| 成员 | 含义 |
| --- | --- |
| `generated` (0) | 缺省。按新生成字段的严格发送方语义校验。生成 `TRACE` 时拒绝 `Authorization`、`Proxy-Authorization` 和 `Cookie`；应用还须排除其他敏感字段（RFC 9110 §9.3.8）。配置生成或重写的字段必须按此规则校验，不能借 `forwarded` 绕过配置边界。 |
| `forwarded` (1) | 转发已接收请求的字段，只切换值语义（见下）；不按新生成的 `TRACE` 拒绝已收到的凭据字段。 |

新生成的请求在 HTTP/1、HTTP/2、HTTP/3 共用以下规则；校验失败时不写入头缓冲区、不占用新流：

- 不生成已知响应专用字段，如 `Set-Cookie`、`Content-Disposition`、`Server`、`Age`、`Expires`、`Allow`、`Vary`、`Location`、`Retry-After`、`Accept-Ranges`、`WWW-Authenticate`、`Proxy-Authenticate`。`Accept` 和 `Accept-Encoding` 则可双向使用。原样转发不等同于生成（[RFC 9110 §§2.2、10、12.5](https://www.rfc-editor.org/rfc/rfc9110.html#section-2.2)）。
- `QUERY` 必须带合法的 `Content-Type`，即使内容为空；转发时不补造媒体类型（[RFC 10008 §§2–2.1](https://www.rfc-editor.org/rfc/rfc10008.html#section-2)）。
- `Accept` 检查媒体范围，`Accept-Encoding` 和 `Accept-Charset` 检查 token，`Accept-Language` 检查基本语言范围（`*` 或 1 至 8 个字母，后续每个 `-` 子段为 1 至 8 个字母或数字，RFC 4647 §2.1）。四者均可带权重（`0` 至 `1`，小数至多三位）。允许单行空列表，但不得生成空成员，包括空行与同名字段合并产生的空成员（RFC 9110 §§5.6.1、12.4.2、12.5.1–4）。
- `Content-Language` 描述表示的目标受众所用的自然语言，不必列出内容中出现的所有语言。值为语言标签列表（如 `zh-Hant-TW, en`），不接受 `*` 或权重。空列表只能单独一行。检查标签结构和重复变体，支持私用和历史保留标签，不查询 IANA 注册表。扩展标识符可混用数字和字母，同一标签内不得重复（忽略大小写，`x-` 后的私用部分除外）。见 [RFC 9110 §8.5](https://www.rfc-editor.org/rfc/rfc9110.html#section-8.5)、[RFC 5646 §2.2.6](https://www.rfc-editor.org/rfc/rfc5646.html#section-2.2.6)。
- `Cache-Control` 是指令列表，空列表只能单独一行。`max-age`、`min-fresh` 等秒数必须为不加引号的十进制数字，`max-stale` 可省略参数；请求 `no-cache`、`no-store` 等不带参数。扩展指令可带 token 或带引号字符串，`=` 两侧不得留空白。原样转发不按新生成的指令重验（[RFC 9111 §5.2](https://www.rfc-editor.org/rfc/rfc9111.html#section-5.2)）。
- `Date` 和 `Max-Forwards` 各只允许一行；前者使用 IMF-fixdate，后者为非空十进制数字串，允许前导零（§§5.3、5.6.7、6.6.1、7.6.2）。
- `From` 只能有一行，值是单个邮箱（例如 `robot@example.org` 或 `"Web Robot" <robot@example.org>`），不是地址列表。允许带引号的本地部分、域字面量和嵌套注释，不生成已废弃的地址语法（[RFC 9110 §10.1.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-10.1.2)、[RFC 5322 §3.4](https://www.rfc-editor.org/rfc/rfc5322.html#section-3.4)）。
- 请求中的 `Last-Modified` 使用 IMF-fixdate，`ETag` 使用单个强或弱实体标签。两者各只允许一行，`ETag` 可放在头部或尾部，但不能同时出现在两处（[RFC 9110 §§5.3、8.8](https://www.rfc-editor.org/rfc/rfc9110.html#section-8.8)）。
- `Alt-Used` 只能有一行，标明实际使用的替代服务主机和可选端口，如 `alt.example:8443`，不带用户信息或路径。`Alt-Svc` 用于响应，不能在请求中生成（[RFC 7838 §§3、5](https://www.rfc-editor.org/rfc/rfc7838.html#section-5)）。
- 请求和响应（含 `103`）生成 `Link` 时，每个链接须有 `<URI-Reference>` 和唯一的 `rel`，如 `</index>; rel=next`。空列表只能单独出现，转发不按生成规则重写收到的值（[RFC 8288 §3](https://www.rfc-editor.org/rfc/rfc8288.html#section-3)）。
- `Via` 每项为 `[协议名/]版本`、至少一个 SP 或 HTAB、接收节点及可选的空白分隔注释。新生成的节点名必须是 token，可带十进制端口；IPv6 节点请用代号，不直接写 `[地址]`。注释允许嵌套、转义和逗号，如 `HTTP/1.1 edge:8080 (east, a), 2 relay`。原样转发保留收到的值（RFC 9110 §§2.2、7.6.3）。
- `Content-Encoding` 是编码 token 列表。它与 `Via` 都可单独发送一行空列表，但不得生成空成员，重复行也不能夹带空行；响应同样适用（RFC 9110 §§5.6.1、8.4）。实际应用编码时仍须指定非空列表。
- `User-Agent` 以产品名开头，可紧跟 `/版本`，名称与版本均为非空 token。后续产品或注释前至少有一个 SP 或 HTAB。生成 `User-Agent`、`Server` 和 `Via` 时，注释可嵌套，反斜线只能转义 `(`、`)` 和 `\`；逗号和双引号直接写入。原样转发不受此限制（[RFC 9110 §§5.6.4–5.6.5](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.4)）。
- `Authorization`、`Proxy-Authorization` 必须是单个认证方案名，可用一个或多个 SP 后接 `token68` 或逗号分隔的 `名称=值` 列表。值为 token 或带引号字符串，等号两侧不得有空白。这里只检查通用语法，不解释具体方案；转发时保留原值（[RFC 9110 §§11.2、11.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-11.4)）。
- `Origin` 为 `null` 或以单个空格分隔的 ASCII 来源列表，主机须符合 URI 语法，不得连续重复同一来源。仅通过 WHATWG 序列化检查还不够，例如 `https://a{b}.test` 不能发出（RFC 6454 §§6.2、7.1、7.3，RFC 3986 §3.2.2）。
- 生成 `Access-Control-Request-Headers` 时至少写一个字段名，不得夹带空成员。预检接收时忽略空成员，但仍须校验实际请求的字段名。
- 请求和响应新生成的 `Priority`、`Content-Digest`、`Repr-Digest`、`Want-Content-Digest`、`Want-Repr-Digest` 均为非空结构化字典。字典成员和参数中的布尔真只写键名，如 `Priority: u=2, i`，不写 `i=?1`；顶层布尔项仍写 `Capsule-Protocol: ?1`。空字典省略整个字段（[RFC 9651 §§3.1.2、3.2](https://www.rfc-editor.org/rfc/rfc9651.html#section-3.2)）。
- 同一字段节中，同名字典的成员键跨行也不能重复。每个项和内层列表各自拥有独立的参数名集合，例如 `x=(a;p b;p);p` 合法，`x=(a;p;p)` 不合法。此生成规则也适用于 `CDN-Cache-Control` 字典和 `Accept-Query`、`Capsule-Protocol` 的参数，不改变接收端遇到重复键时以后值为准的规则（[RFC 9651 §§4.1、4.2](https://www.rfc-editor.org/rfc/rfc9651.html#section-4.2)）。
- 新生成的结构化列表和字典以逗号加一个空格分隔成员；参数紧跟分号，内层列表仅在项之间写一个空格，如 `x=(a b);flag, y=()`。接收时仍允许逗号两侧的可选空白、分号后的空格和内层列表中的额外空格（[RFC 9651 §§4.1–4.2](https://www.rfc-editor.org/rfc/rfc9651.html#section-4.1)）。
- 生成结构化数值时不写负零、多余的前导零或小数末尾多余的零；整数值的小数保留一位，如 `1.0`。接收时仍按数值解析 `02`、`-0`、`1.00` 等写法（[RFC 9651 §§4.1.4–4.1.5](https://www.rfc-editor.org/rfc/rfc9651.html#section-4.1.4)）。
- 以上结构化字典以及 `Capsule-Protocol`、`CDN-Cache-Control` 的定义引用 RFC 8941。生成时，包括扩展成员、内层列表和参数在内，都不能使用 RFC 9651 新增的 Date（`@0`）或 Display String（`%"text"`）类型；接收时仍按新版语法识别未知扩展（[RFC 9651 §2.4](https://www.rfc-editor.org/rfc/rfc9651.html#section-2.4)）。
- 生成 `Content-Digest` / `Repr-Digest` 时，成员为字节序列，Base64 按需补齐 `=` 且填充位为零。`sha-256` 和 `sha-512` 的摘要分别须为 32 和 64 字节；扩展算法不限定长度。不重算摘要，也不对接收或转发的字段施加此长度检查。两种 `Want-` 偏好的成员为 `0..10` 的整数，例如 `sha-256=10, sha-512=0`（[RFC 9530 §§2–4、7.2](https://www.rfc-editor.org/rfc/rfc9530.html#section-7.2)）。
- `Forwarded` 各行是非空的逗号列表。每个元素可用分号分隔参数，同一元素内参数名不得重复（不区分大小写）。`host` 按 HTTP `Host` 语法校验，端口为零个或多个十进制数字，不要求可拨号；`for` / `by` 节点的端口为 1–5 位数字或混淆标识。另校验 `proto`，保留合法扩展参数（RFC 7239 §§4–6、RFC 3986 §3.2.3）。
- `Early-Data` 只允许在请求头中发送一行 `Early-Data: 1`，转发也一样。接收时保留原始字段行，哪怕重复、为空或值不合法，只要出现即表示请求可能被重放。`Connection` 不得提名它（[RFC 8470 §5.1](https://www.rfc-editor.org/rfc/rfc8470.html#section-5.1)）。
- `Referer`、`Content-Location` 各只允许一行，值为绝对或相对 URI 引用，不得带片段。HTTP(S)、WS(S) 及继承方案的 `//` 引用要求非空主机且不得带用户信息；FTP 也要求非空主机，但允许用户信息（[RFC 1738 §3.2](https://www.rfc-editor.org/rfc/rfc1738.html#section-3.2)）。`Referer` 对所有方案禁止用户信息；驱动还须防止用户代理在明文请求中发送安全来源（RFC 9110 §§4.2、8.7、10.1.3，RFC 6455 §3）。`Capsule-Protocol` 只允许一个结构化布尔项（RFC 9297 §3.4）。
- `If-Match` 和 `If-None-Match` 各自接受单独的 `*`、单独的空列表或可跨多行的实体标签列表。标签中的逗号和反斜线是普通数据。`If-Modified-Since`、`If-Unmodified-Since` 和日期形式的 `If-Range` 必须使用 IMF-fixdate（§§5.6.7、8.8.3、13.1）。
- `If-Range` 必须与 `Range` 同时出现，次序不限；只允许强实体标签或日期。使用日期时，调用方须确保没有对应实体标签且该日期是强验证器（§13.1.5）。
- `Range` 必须是 `单位=非空范围列表`，等号后允许可选空白（[RFC 9110 §14.1.1 勘误 7306](https://www.rfc-editor.org/errata/eid7306)）。`none` 是保留字，不能用作范围单位。`bytes` 接受 `first-last`、`first-`、`-suffix`，即使超出 `uint64_t` 也校验 `first <= last`，不根据本地表示长度判断能否满足；扩展单位按 `other-range` 检查成员（不含逗号的可见 ASCII）。
- `Content-Range` 只允许一行。`bytes` 接受 `first-last/总长`、`first-last/*` 或 `*/总长`，须满足 `first <= last`，已知总长须大于 `last`。扩展单位的位置格式由该单位定义。部分 `PUT` 需要客户端与源站事先约定，字段合法不代表服务器支持部分更新（[RFC 9110 §§14.4–14.5](https://www.rfc-editor.org/rfc/rfc9110.html#section-14.4)）。

`forwarded` 的契约：

- 只切换值语义：上述协商、条件与范围字段以及 `Date`、`Max-Forwards`、`User-Agent`、`Forwarded`、`Content-Type`、`Content-Language`、`Content-Location`、`Referer`、`Capsule-Protocol`、`Origin`、`Access-Control-Request-Method`、`Access-Control-Request-Headers` 原样保留。代理须在转发 TRACE / OPTIONS 前自行检查并更新 `Max-Forwards`，为零时不得转发（RFC 9110 §7.6.2）。`Content-Encoding` 与 HTTP/1 `Upgrade` 容忍合法列表空成员（包括空列表），不要求重建列表，非空成员仍须符合 coding token / upgrade protocol 语法；未知但合法的 content coding 不因本地不支持解码而被丢弃。依据 [RFC 9110 §2.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-2.2)，generate 不包括 forward；[§5.6.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.1) 区分发送方新生成列表与接收方空成员容忍义务。OPTIONS 携带内容须有 `Content-Type` 是 §9.3.7 的生成要求，转发时不补造该字段；TRACE 请求仍禁止内容。
- 不改变：字段名 / 值字节安全与 CRLF 注入防护、字段节大小、方法 / 目标、Host / authority 一致性、内容分帧、`Content-Length` / `Expect` 所有权、单值字段次数。`Authorization` 和 `Proxy-Authorization` 各只允许一行（RFC 9110 §§5.3、11.4）。即使接收端容忍重复 `User-Agent` 或条件日期，转发写出器也不放行这些重复字段。
- 非法枚举值被拒绝：HTTP/1 返回 `invalid_header`，HTTP/2 与 HTTP/3 返回 `invalid_message`，不写出请求、不占用新流。
- 代理仍负责按 [RFC 9110 §7.6.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.6.1) 移除 / 重建逐跳字段；`Connection`、`TE`、`Trailer` 及协议专属限制不放宽：HTTP/1 `Upgrade` 仍须有正确的 `Connection: Upgrade`，HTTP/2 继续禁止 `Connection`、`Upgrade` 等逐跳字段（RFC 9113 §8.2.2），CONNECT-UDP 的 `Capsule-Protocol` 与禁止表示 / 分帧字段规则仍生效。新生成的专用 WebSocket 握手与 PUSH_PROMISE 仍按 `generated` 检查。
- 不要把收到的字段当作新配置字段逐项送入 [`is_valid_http_request_application_field`](#api-http-request-h)。

写出请求时，单独一行 `Trailer` 或 HTTP/1 `TE` 可表示空列表；同名字段有多行时各行都不得为空，否则合并会产生空成员（RFC 9110 §§5.2、5.6.1.1）。HTTP/2 和 HTTP/3 发送的 `TE` 只允许非空 `trailers` 列表，均将一行中重复的 `trailers` 规范化为单个 `trailers`，字段节预算按实际编码的值计算。HTTP/3 接收端受 nghttp3 限制，可能拒绝对端直接发来的重复成员列表。

`http_request_head_kind`：仅由方法与 `protocol_` 推导出的请求头种类。

| 成员 | 含义 |
| --- | --- |
| `regular` (0) | 非 CONNECT 方法且无 protocol。 |
| `connect` (1) | 无 protocol 的 CONNECT：到 `authority_` 的隧道（RFC 9110 §9.3.6）；无 scheme、无 target。 |
| `extended_connect` (2) | 带 protocol 的 CONNECT：Extended CONNECT（RFC 8441、RFC 9220），仅 HTTP/2 与 HTTP/3 承载。 |
| `protocol_upgrade` (3) | 带 protocol 的 GET：该协议的 HTTP/1.1 Upgrade 请求；HTTP/1 writer 用它生成 connect-udp 请求（RFC 9298 §3.2）。 |

#### 5.4.2 `struct http_request_head_view`

消费者：`prepare_http1_client_request()`（[`"ruvia/http1_client_request.h"`](#api-http1-client-request-h)）、`http2_connection::submit_request_head()` / `submit_push_request()`（[`"ruvia/http2_connection.h"`](#api-http2-connection-h)）、`http3_connection::submit_request_head()`（[`"ruvia/http3_connection.h"`](#api-http3-connection-h)）以及 CONNECT-UDP 校验器（[`"ruvia/http_connect_udp.h"`](#api-http-connect-udp-h)）。字符串字面量、`std::string_view` 与拥有型字符串左值是合法输入；拥有型字符串临时量与临时首部容器在编译期被拒绝。所有视图必须存活且不变，直到消费它的同步准备或提交调用返回。

| 字段 | 语义 |
| --- | --- |
| `method_` | 请求方法，缺省 `"GET"`。 |
| `protocol_` | Extended CONNECT 的 `:protocol`，或 HTTP/1.1 Upgrade token；缺省无。 |
| `scheme_` | 缺省 `"https"`；HTTP/2 / HTTP/3 读取。HTTP/1 对 `regular` 与 `protocol_upgrade` 请求从其 `http_origin_view` 实参取 scheme 与 authority。 |
| `authority_` | HTTP/2 / HTTP/3 读取；`connect` 请求在所有版本中都用它命名隧道目标（形如 `example.test:443`）。 |
| `target_` | origin-form（或 asterisk-form）请求目标，即 HTTP/2 / HTTP/3 的 `:path`；缺省 `"/"`。 |
| `headers_` | 借用的首部表；HTTP/1 writer 允许它与写出的头缓冲重叠。 |
| `content_` | 请求内容计划，缺省 `none()`（不发送内容分帧）；`bytes()` 借用的内容须存活且不变直到运行时发送完毕；流式与“已知长度无字节”计划表示运行时稍后写入的内容。见 [`"ruvia/http_request_content_plan.h"`](#api-http-request-content-plan-h)。 |
| `expectation_` | 发送方期望策略，缺省 `none`。 |
| `field_source_` | 字段来源，缺省 `generated`。普通、CONNECT、Extended CONNECT 与 CONNECT-UDP 请求一致消费。 |
| `kind()` | 按上表推导种类；protocol 出现在 CONNECT 与 GET 以外的方法上时返回 `std::nullopt`，所有消费者都拒绝此类请求头。方法比较区分大小写。 |

`content_` 与 `expectation_` 只属于 `regular` 请求，其他种类不携带请求内容。

HTTP/2 与 HTTP/3 的类型化 CONNECT（含 Extended CONNECT）可以发送 `TE: trailers`，表示愿意接收普通非 2xx 响应的尾部字段；该字段不允许 CONNECT 请求发送 `Trailer` 声明或消息内容，也不改变成功响应的隧道语义（RFC 9110 §§6.5、9.3.6，RFC 9113 §8.2.2，RFC 9114 §4.2）。

### 5.5 [`"ruvia/http_request.h"`](../ruvia-http/include/ruvia/http_request.h)
<a id="api-http-request-h"></a>

服务端接收请求的语义模型 `http_request`（零拷贝借用协议输入）、直接构造已解析请求的 `make_http_request`、请求 Trailer 收集器 `http_request_trailers` 与预校验转移载体 `http_validated_request_trailers`，以及请求托管字段、应用字段校验谓词与 Cookie 辅助查询。

#### 5.5.1 请求字段谓词与自由函数

| 函数 | 语义 |
| --- | --- |
| `is_http_protocol_managed_request_field(name)` | HTTP 协议层在为请求分帧和传输时自行生成或解释的字段：`Host`（RFC 9110 §7.2）、消息分帧 `Content-Length`、`Transfer-Encoding`、`Trailer`（§6.5、§8.6）、`Expect`（§10.1.1）、连接管理 `Connection` 及连接专属 `Keep-Alive`、`Proxy-Connection`、`TE`、`Upgrade`（§7.6.1）。代替应用构造请求的组件拥有这些字段，不得从应用接受。名称不区分大小写。 |
| `is_valid_http_request_application_field(name, value)` | 在应用配置或请求构造边界校验单个出站请求首部，`noexcept`、不分配。检查名称 token、规范化值（RFC 9110 §5.5，拒绝首尾 SP / HTAB 与非法控制字节），拒绝上述协议托管字段和已知响应专用字段（不区分大小写），并复用[新生成请求](#api-http-request-head-view-h)的单字段语法校验；合法未知扩展及其空值允许。HTTP 各版本的 `TE` 差异已被托管字段边界排除，因此无版本参数。不保留输入或跨调用状态；同名多行、`If-Range` 与 `Range` 配对等完整消息约束由最终写出器检查。不得用于响应首部（用 [`is_valid_http_response_field`](#api-http-field-syntax-h)）或接收方校验。 |
| `http_canonical_extended_connect_protocol(protocol)` | `websocket`、`connect-udp`、`connect-ip` 不区分大小写，返回注册的小写拼写（静态存储），其他协议原样返回并借用 `protocol`。HTTP/2 和 HTTP/3 发送时使用规范拼写；接收事件的 `protocol()` 保留线上原文，`connect_protocol()` 返回规范名（[RFC 9110 §16.7](https://www.rfc-editor.org/rfc/rfc9110.html#section-16.7)、RFC 8441 §4、RFC 9220 §3、RFC 9298 §3.4、RFC 9484 §4.4）。 |
| `http_request_options` / `make_http_request(...)` | 不经线格式解析直接构造语义请求（4 参数快捷重载与完整选项聚合重载），见 5.5.4。 |
| `is_valid_http_connect_authority(authority)` | RFC 9110 CONNECT authority-form：须有非空 host 与显式端口。 |
| `is_valid_http_origin_form_target(target, policy = strict_rfc3986)` | 无分配校验 origin-form 请求目标（`strict_rfc3986` 仅允许 RFC 3986 ASCII 路径/查询字节，`proxy_preserve_utf8` 额外允许良构非 ASCII UTF-8 字节；非法枚举值返回 `false`）；服务端路由与出站 HTTP / WebSocket 客户端共用同一规则。 |
| `parse_http_request_target(method, target, policy)` | 按给定目标策略拆解 RFC 9112 §3.2 请求目标，产出借用 `target` 的 `http_request_target_view`。 |
| `unique_request_cookie(request, name)` | 区分大小写的 `Cookie` 三态唯一查找（`absent` / `found` / `repeated`），结果视图借用 `request` 的首部文本；跨多行 `Cookie` 字段扫描所有 cookie-pair。 |
| `request_cookie_fields(request)` | 展开请求中全部 `Cookie` 字段为线序的 `(name, value)` 对；返回 `std::vector<http_header_view>` 仅拥有描述符，各视图借用 `request` 的字段文本。 |

#### 5.5.2 `class http_validated_request_trailers` 与 `class http_request_trailers`

| `http_request_trailer_status` 成员 | 含义 |
| --- | --- |
| `accepted` (0) | 校验并接纳成功。 |
| `invalid_field` (1) | 名称或值语法非法；`append_received` 中还包括伪首部字段（RFC 9113 §8.1、RFC 9114 §4.3）与非小写名称。 |
| `forbidden_field` (2) | `append` 时名称不允许出现在请求 Trailer 中（RFC 9110 §6.5.1）。 |
| `section_too_large` (3) | 加入后超出 Trailer 字段节的字节或行数预算。 |

`http_validated_request_trailers` 是由多路复用流结束事件 [`http_stream_message_end_event::take_validated_trailers()`](#api-http-multiplexed-stream-h) 产出的预校验、预计费请求 Trailer 载体（无公开带参构造，仅默认构造空载体与移动构造；不可拷贝或移动赋值）。`fields()` 与 `budget()` 左值借用内部字段块和已计预算（右值重载删除）；`take_fields() &&` 移出字段块并将预算重置为 `http_trailer_section_budget()`。

`http_request_trailers` 独立于初始请求头拥有解码后的终止请求字段；驱动在报告请求体成功结束之前填充它。字段节必须符合 [`http_field_section_budget`](#api-http-field-section-budget-h) 的字节与行数规则，起点为 `http_trailer_section_budget()`。无论经哪个重载或协议加入，保留的字段名一律为小写。不可拷贝、支持 `noexcept` 移动构造与移动赋值。

| 成员 | 语义 |
| --- | --- |
| `append(name, value)` / `append(const http_header_range_view&)` | 生成方追加，全有或全无：先对全部字段计预算并校验，任何一个失败则返回对应状态且对象不变；成功后以小写名复制保存并返回 `accepted`。已收到空的 `Content-Digest` 或 `Repr-Digest` 时，追加同名行会使合并后的字典以逗号开头，返回 `invalid_field`。`const http_header_range_view&` 统一接受任意满足 [`http_header_field_source`](#api-http-header-views-h) 的字段集合。不允许出现在请求 Trailer 中的名称报告 `forbidden_field`。分配失败抛 `std::bad_alloc`，对象不变。 |
| `append_received(http_header_block&&)` | 接管解码器发布的请求 Trailer 字段块（HTTP/1 的 `decoder.extract_trailers()`，或 HTTP/2 / HTTP/3 消息结束事件的 `take_trailers()`）。每行必须是名称小写的合法普通字段，否则整段返回 `invalid_field`。所有传入行均计入字节和行数预算，超限返回 `section_too_large`；禁用字段计入预算后丢弃（RFC 9110 §6.5.1、RFC 9112 §7.1.2），其余行保持顺序。成功才消耗源块并返回 `accepted`；目标没有已保存字段时直接移入过滤后的块。 |
| `adopt_validated(http_validated_request_trailers&&)` | 直接接管多路复用流已校验并计费的 `http_validated_request_trailers`（跳过重复语法校验）；合并预算超限时返回 `section_too_large` 且不改变原对象。 |
| `take_fields() &&` | 移出已保存字段并把预算重置为 `http_trailer_section_budget()`；仅限右值调用。 |
| `fields() const&` | 借用已保存字段，有效至下一次追加、`take_fields()` 或对象销毁；右值重载删除。 |
| `field(name) const&` | 不区分大小写，第一条匹配行优先（见 [接收字段单值查找统一规则](#api-http-header-views-h)）；右值重载删除。 |

- 接收和生成均先校验整段；失败不会追加部分字段，也不消耗剩余预算。

#### 5.5.3 `class http_request`

`http_request` 拥有紧凑的首部描述符块（至多 16 条字段内联零堆分配，超出时溢出至堆数组；协议字段数上限与对象布局无关），字段文本与正文仍借用协议输入；对象只由解析器或 `make_http_request` 产生（无公开默认构造）。不可拷贝；移动构造转移描述符块；移动赋值先整体接管新对象再释放旧存储，不分配。所有返回的视图借用协议输入缓冲（或 `make_http_request` 的调用方存储），并在 `headers()` / `body()` 等左值限定访问器上额外受本对象生存期约束。

| 成员 | 语义 |
| --- | --- |
| `method()` / `known_method()` | 方法原文 / 已知方法分类（[`http_known_method`](#api-http-message-h)，未知方法为 `unknown`）。 |
| `target()` | 请求目标原文。HTTP/2 / HTTP/3 中为 `:path`。 |
| `scheme()` / `authority()` | 请求 scheme 与 authority（HTTP/2 / HTTP/3 来自伪首部）。 |
| `protocol()` | HTTP/2 / HTTP/3 `:protocol` 伪首部（RFC 8441 / RFC 9220 Extended CONNECT）；HTTP/1 请求及未携带 `:protocol` 的请求为空。 |
| `target_form()` | [`http_request_target_form`](#api-http-message-h)。 |
| `path()` | 保持百分号编码。origin-form：第一个 `?` 之前的部分。absolute-form：authority 之后的路径组成部分，路径为空时为 `"/"`；但 `OPTIONS` 且路径为空、无 `?` 时为 `"*"`（RFC 9112 §3.2.4）。asterisk-form：`"*"`。authority-form（CONNECT）：整个目标（即 authority）。 |
| `raw_query()` | 原 `query_string()` 更名为 `raw_query()`。零拷贝借用 origin-form 或 absolute-form 目标中第一个 `?` 之后的原文，不含分隔符；保留后续 `?`、`+`、百分号编码、重复键和空段。无查询、仅有尾部 `?`、asterisk-form 或 authority-form 均返回空视图。 |
| `protocol_version()` | [`http_protocol_version`](#api-http-message-h)。 |
| `headers() const&` | 语义上的普通字段，不是线格式首部块的逐字节副本：HTTP/1 保留已接受的字段名拼写，但去除字段分帧 / OWS，并在 absolute-form 或 authority-form 目标下替换冲突的 `Host` 值；HTTP/2 字段名为小写，伪首部经 `method()` / `scheme()` / `authority()` / `protocol()` / `target()` 暴露，拆分的 `Cookie` 字段被合并，缺少 `Host` 时由合法 `:authority` 合成。重复普通字段保持线序。`Content-Type` 作为元数据保留、不解析媒体类型语法（解释或拒绝由应用负责）；`Content-Encoding` 在准入时同样只是元数据，内容编码解析器在选择解码器前校验完整栈；`Origin` 与 CORS 预检字段是元数据而非传输分帧，应用须先校验再推导任何跨源许可。右值重载删除。 |
| `body() const&` / `body_bytes() const&` | 已缓冲请求体的文本 / 字节视图（同一存储）；右值重载删除。 |
| `header(name)` | 不区分大小写的语义查找，第一条匹配行优先。 |
| `unique_header(name)` | 不区分大小写的三态查找：两行及以上为 `repeated`，否则 `found` 带唯一值；已知字段种类为 O(1)。值借用请求首部文本。 |
| `last_raw_query_value(raw_name)` | 在编码后的查询串上精确原文查找：`raw_name` 与返回值都保持百分号编码字节，不做 `application/x-www-form-urlencoded` 的 `+` 转换；重复参数时后者优先。 |
| `cookie(name)` | 区分大小写的 Cookie 查找；跨字段行按线序第一个匹配的 cookie-pair 优先。返回视图借用首部文本。 |

查找方法的首行 / 三态选择遵循 [接收字段单值查找统一规则](#api-http-header-views-h)。

#### 5.5.4 `make_http_request`

`make_http_request(method, target, headers, body = {})` 与 `make_http_request(const http_request_options& options)` 不解析线格式请求头，直接构造语义请求（后者还可显式指定 `protocol_version_`、`scheme_`、`authority_`、`protocol_` 与 `request_target_policy_`）：

- 首部名称 / 值与正文字节借用调用方；按首部条数精确分配描述符。调用方必须在返回的请求使用期间保持所有文本与正文存储存活。`method` / `target`（及 `options` 中所有文本字段）为 `borrowed_text`，`body` / `options.body_` 为 `borrowed_span<std::byte>`（`borrowed_bytes`），二者都拒绝临时拥有型容器。
- **两重载的 `headers` 借用防线差异**：4 参数重载的 `headers` 为同步消费的 [`argument_list<http_header_view>`](#api-borrowed-text-h)，在函数返回前即拷入 `http_request` 内部描述符块，因此接受 `{{"host", "example.test"}}` 花括号列表或临时 `std::vector<http_header_view>`，**但各 `http_header_view` 指向的字段名与字段值字符存储仍被返回的 `http_request` 借用，必须活过 `http_request`**；`http_request_options::headers_` 是可跨表达式留存的结构体字段 [`borrowed_http_headers`](#api-http-header-h)（`borrowed_span<http_header_view>`），在编译期直接拒绝花括号列表与临时拥有型容器。
- 方法、目标或首部字段非法时返回对应的 `http_parse_error`（需要 HTTP 状态时用 `make_http_protocol_error` 映射）。首部字段经过与 HTTP/1、HTTP/2 解析器相同的接收方字段规则，因此重复的 singleton 字段（如 `Range`、`If-Range`）被拒绝，而不是解析为其中一行。
- 首部节超出 `http_field_section_budget` 规则（`max_http_header_bytes`、`max_http_header_fields`）时返回 `header_too_large`。
- 同时提供 `Host` 和 authority 时，HTTP/1 按目标重写 `Host`，排除用户信息与 `@`，不能表示为有效 `Host` 时返回 `invalid_host`（RFC 9112 §3.2）。HTTP/2 按 URI 规则比较（包括 HTTP、HTTPS、WS、WSS 和 FTP 的默认端口），HTTP/3 逐字节比较。普通 WS(S) 目标的 authority 不得包含用户信息；FTP 的 authority 可含用户信息，但其后必须有主机。WebSocket Extended CONNECT 显式指定方案时只能用 `http` 或 `https`（RFC 8441 §4、RFC 9220 §3）。
- 不解释正文分帧字段，因为此 API 表示已经解析完毕的请求。

```cpp
const std::array headers{ruvia::http_header_view{"host", "example.test"},
                         ruvia::http_header_view{"content-type", "text/plain"}};
const auto request = ruvia::make_http_request("POST", "/items?id=1&q=a+b%26c", headers);
// request->path() == "/items", request->raw_query() == "id=1&q=a+b%26c"
// request->header("Content-Type") == "text/plain"
```

### 5.6 [`"ruvia/http_request_expectation.h"`](../ruvia-http/include/ruvia/http_request_expectation.h)
<a id="api-http-request-expectation-h"></a>

`Expect` 字段（RFC 9110 §10.1.1）的发送方合法性检查与接收方增量状态，HTTP/1 与 HTTP/2 共用，保证两者对 `100-continue` 得出相同结论。

#### 5.6.1 类型与函数

`http_client_request_expectation`：与传输无关的发送方策略，覆盖 RFC 9110 唯一标准化的请求期望；所有请求 writer 自行生成 `Expect` 字段。`none`（0）表示不发送 `Expect`；`continue_`（1）表示发送 `Expect: 100-continue` 并在收到 `100 (Continue)`、最终响应或本地超时手动放行前暂缓请求内容（仅在请求携带内容时合法）。

`http_request_content_indication`：分帧 / 生命周期所有者是否已确认请求内容将跟随初始头。保持强类型：HTTP/1 从请求体计划推导；HTTP/2 结合接收半流与剩余内容状态，使仅含元数据或已知为空的开放流不会冒充待接收内容。

| 成员 | 含义 |
| --- | --- |
| `no_content` (0) | 没有内容跟随。 |
| `will_follow` (1) | 内容将跟随初始头。 |

`http_unsupported_expectation_policy`：产品是否接受未知期望扩展。两种策略下 `Expect` 都是合法语法；HTTP 契约负责显式拒绝策略选定的协议响应。

| 成员 | 含义 |
| --- | --- |
| `ignore` (0) | 忽略不支持的期望成员。 |
| `reject` (1) | 以 `417 (Expectation Failed)` 拒绝。 |

`http_server_expectation_plan`：服务端对期望的处置。

| 成员 | 含义 |
| --- | --- |
| `no_action` (0) | 无需动作。 |
| `send_continue` (1) | 应发送 `100 (Continue)`。 |
| `reject_unsupported` (2) | 应以 `make_http_unsupported_expectation_error()` 拒绝。 |

`http_request_content_release_status`：HTTP/2 与 HTTP/3 客户端在 `100-continue` 等待定时器到期后手动解除请求内容门控（RFC 9110 §10.1.1）的结果，见 [`http2_connection::release_request_content`](#api-http2-connection-h)、[`http3_connection::release_request_content`](#api-http3-connection-h)。HTTP/1 由 [`http1_client_response_parser::release_request_content`](#api-http1-client-response-h) 接收此通知，不返回状态。

| 成员 | 含义 |
| --- | --- |
| `released` (0) | 已从等待 `100 (Continue)` 门控态切换为允许发送请求内容。 |
| `not_pending` (1) | 当前流或交换未处于等待 `100 (Continue)` 的门控态（未启用 `Expect: 100-continue` 或此前已收到 `100` / 已放行）。 |
| `closed` (2) | 流或交换已结束、已收到取消内容的最终响应或连接已关闭，不得再发送请求内容。 |

| 符号 | 语义 |
| --- | --- |
| `is_valid_http_client_expectation(expectation, content)` | RFC 9110 §10.1.1 禁止客户端对无内容请求生成 `100-continue`：`expectation == none` 为 `true`，`expectation == continue_` 仅当 `content == will_follow` 时为 `true`（未知枚举值返回 `false`）。 |
| `make_http_unsupported_expectation_error()` | 返回 `http_protocol_error(http_status::expectation_failed, static_text{"unsupported_expectation"}, "unsupported Expect header")`。 |
| `http_request_expectations` | 接收方对 `Expect` `#list` 的定长增量状态（平凡可拷贝，至多 1 字节）。重复字段行延续同一逻辑列表；空成员被忽略。唯一标准化成员是 `100-continue`（不区分大小写匹配）；其他非空成员一律记为“unsupported”这一语义事实，交由产品政策处理。 |
| `update(value)` | 并入一个字段行的值；引号可跨同名行，行间逗号和引号内的 `100-continue` 均是参数值的一部分，不触发继续发送。 |
| `has_continue()` / `has_unsupported()` | 是否见过 `100-continue` / 其他成员。 |
| `ignore_continue()` | 清除 continue 事实：RFC 9110 要求 HTTP/1.0 接收方忽略 `100-continue`；unsupported 事实保留，以便产品仍可应用其扩展支持政策。 |
| `server_plan(content, unsupported_policy)` | 有 unsupported 且策略为 `reject` → `reject_unsupported`；否则有 continue 且 `content == will_follow` → `send_continue`；否则 `no_action`。 |
| `continue_before_switching_protocols()` | RFC 9110 §7.8：服务端同时收到 `Upgrade` 与含 `100-continue` 的 `Expect` 时，必须在 `101 (Switching Protocols)` 之前发送 `100 (Continue)`，即使头之后没有内容。返回 `has_continue()`；unsupported 成员由 `server_plan()` 在接受升级前处理。 |

### 5.7 [`"ruvia/http_request_content_plan.h"`](../ruvia-http/include/ruvia/http_request_content_plan.h)
<a id="api-http-request-content-plan-h"></a>

HTTP/1、HTTP/2、HTTP/3 客户端共用的唯一出站请求内容契约 `http_request_content_plan`：无内容、已知长度（可选附带借用字节）或流式。它决定生成的 `Content-Length`（HTTP/1 无长度流式即 `chunked`）以及请求头是否结束请求流。另含按方法分类的发送方内容语义与项目共用的“无内容”备选项 `http_without_content`。

#### 5.7.1 内容语义分类

按区分大小写的方法和内容指示判断发送方要求。默认按携带内容判断；显式零长度分帧传 `no_content`，此时只有 `QUERY` 仍要求 `Content-Type`。

| 成员 | 含义 |
| --- | --- |
| `no_additional_requirements` (0) | 其他方法：无额外要求。 |
| `forbidden` (1) | `CONNECT`、`TRACE`：不得携带内容。 |
| `content_type_required` (2) | 新生成的 `OPTIONS` 有内容时（RFC 9110 §9.3.7）、`QUERY` 无论有无内容（RFC 10008 §2）均须带 `Content-Type`。 |

#### 5.7.2 `http_request_content_plan` 及其备选项

`http_without_content` 是整个项目所有 variant 共用的唯一空“无内容”备选项。`http_known_length_request_content` 与 `http_streaming_request_content` 没有公开构造函数，只能由 `http_request_content_plan` 的工厂产生。计划可平凡拷贝，长度类型见 [`http_content_length`](#api-http-content-length-h)。

| 成员 | 语义 |
| --- | --- |
| `none()` | 无内容，请求头结束请求流。HTTP/1 客户端为自行生成的非 Upgrade `POST`、`PUT`、`PATCH`、`QUERY` 补 `Content-Length: 0`。 |
| `known_length(length)` | 已知长度、内容在头之后由驱动提交；仅当长度为零时头才结束流。零表示无内容：不要求 OPTIONS `Content-Type`，不能使用 `Expect: 100-continue`；TRACE 省略零值 `Content-Length`。 |
| `bytes(borrowed_text)` / `bytes(span<const std::byte>)` | 借用内容及其精确长度。`bytes("")` 与 `none()` 不同：它要求显式 `Content-Length: 0`，但 `TRACE` 省略该字段。字节必须存活且不变直到发送完毕。 |
| `bytes(range_type&&) = delete` / `bytes(std::initializer_list<element_type>) = delete` | 拒绝临时拥有型字节容器和字节初始化列表（包括具名列表）；`borrowed_text` 重载拒绝临时拥有型字符串。 |
| `streaming(length = {})` | 流式内容，可选预期长度（有值时写出 `Content-Length`，`TRACE` 除外；HTTP/1 无值时为 `chunked`）。已知零长度会保持发送半流打开直至请求完成，不能发送内容，也不能等待 `100 Continue`。 |
| `without_content()` / `known_length_content()` / `streaming_content()` | 当前备选项匹配时返回指向计划内部的指针，否则为 `nullptr`；指针借用计划对象，右值重载删除。 |
| `http_known_length_request_content::length()` | 声明长度。 |
| `http_known_length_request_content::text()` | 由 `bytes()` 工厂设置的借用内容；显式空内容也有值。`known_length(n)` 为 `std::nullopt`（驱动在头之后提交负载）。 |
| `http_streaming_request_content::expected_length()` | 流式工厂给出的预期长度。 |
| `declared_length()` | 请求头声明的 `Content-Length`：已知长度计划为其长度，流式为 `expected_length()`，`none()` 为 `std::nullopt`。 |

HTTP/1 `prepared_http1_client_request::content()` 返回同一计划（见 [`"ruvia/http1_client_request.h"`](#api-http1-client-request-h)）。

```cpp
const std::string payload = R"({"name":"ruvia"})";
ruvia::http_request_head_view head{
    .method_ = "POST",
    .target_ = "/items",
    .content_ = ruvia::http_request_content_plan::bytes(payload),  // 借用 payload
};
```

### 5.8 [`"ruvia/http_request_body_failure.h"`](../ruvia-http/include/ruvia/http_request_body_failure.h)
<a id="api-http-request-body-failure-h"></a>

服务端驱动在执行 HTTP 拥有的请求内容契约时检测到的请求体失败，以及它们与请求解码错误到 `http_protocol_error` 的映射：驱动提供运行时字节上限与 I/O 完成事实，HTTP 拥有最终响应状态与诊断。

#### 5.8.1 类型与函数

| `http_request_body_failure` 成员 | 含义与 `make_http_protocol_error` 映射 |
| --- | --- |
| `too_large` (0) | 请求体超过上限 → `413 content_too_large`，`"request_body_too_large"`。 |
| `incomplete` (1) | 请求体未完整到达 → `400 bad_request`，`"incomplete_request_body"`。 |
| `buffer_limit` (2) | 入站缓冲容量耗尽 → `503 service_unavailable`，`"inbound_buffer_limit"`。 |

枚举外的值映射为 `400`，`"invalid_request_body"`。

| `http_coding_field` 成员 | 含义 |
| --- | --- |
| `content_encoding` (0) | 解码失败的 coding 来自 `Content-Encoding`。 |
| `transfer_encoding` (1) | 解码失败的 coding 来自 `Transfer-Encoding`。 |

`make_http_protocol_error(error, field)`：请求体的 `Content-Encoding` 或 `Transfer-Encoding` 无法解码时的状态（[`http_content_decode_error`](#api-http-content-coding-h)），同一解码错误按字段给出不同状态：

| 条件 | 结果 |
| --- | --- |
| `decoded_size_exceeded`（任一字段） | 同 `too_large`（413）。 |
| `transfer_encoding` + `unsupported_coding` | `make_http_protocol_error(http_parse_error::unsupported_transfer_encoding)`（501）；实际不会出现，分帧阶段已先以 501 拒绝此类栈。 |
| `transfer_encoding` + 其他错误 | `400`，`"invalid_transfer_coding_body"`。 |
| `content_encoding` + `unsupported_coding` | `415 unsupported_media_type`，`"unsupported_content_coding"`。 |
| `content_encoding` + 其他错误 | `400`，`"invalid_content_coding"`。 |

`make_http_protocol_error` 是按各族错误枚举重载的唯一映射重载集，其余重载见各错误族所在头（如 [`"ruvia/http_protocol.h"`](#api-http-protocol-h)）。

| 函数 | 语义 |
| --- | --- |
| `http_request_body_size_failure(size, limit)` | `limit.exceeds(size)` 时返回 `too_large`，否则 `std::nullopt`（`protocol_byte_limit` 见 [`"ruvia/http_protocol.h"`](#api-http-protocol-h)）。 |
| `http_request_body_addition_failure(current_size, additional_size, limit)` | `limit.addition_exceeds(current_size, additional_size)` 时返回 `too_large`（不溢出地判断追加后是否超限），否则 `std::nullopt`。 |

### 5.9 [`"ruvia/http_client_response_head.h"`](../ruvia-http/include/ruvia/http_client_response_head.h)
<a id="api-http-client-response-head-h"></a>

客户端收到的最终响应头 `http_client_response_head`（拥有字段数据，原始输入可在解析完成后释放），以及提供给外部请求体写入器的响应侧信号。HTTP/1 响应计划与 HTTP/2、HTTP/3 响应事件产出同一类型与信号。

#### 5.9.1 类型

| `http_client_request_content_signal` 成员 | 含义 |
| --- | --- |
| `continue_` (0) | 请求内容仍受 `Expect: 100-continue` 门控时收到不要求关闭的 `100 (Continue)`：外部写入器开始发送请求内容。 |
| `exchange_complete` (1) | 请求内容仍受 `Expect` 门控（尚未收到 `100 (Continue)`）时收到最终响应头（RFC 9110 §10.1.1），HTTP/1、HTTP/2、HTTP/3 一致。HTTP/1 另有一种情况：响应将关闭连接，而外部写入器尚未写完请求内容（内容待发送、仍在等待 `100`，或已收到 `100` 但内容未完成），此时同样发出该信号。只有此信号取消待发送的请求内容；未收到它时，即使已收到提前的最终响应，写入器仍须完成请求（RFC 9110 §7.5）。 |

`http_client_response_head` 拥有响应字段；解码无字段的响应头不分配字段存储。对象只由协议解析器 / 事件产生（无公开构造函数）。HEAD 响应的字段即使在状态 205 下也仍是元数据：`Content-Length` 不会成为该响应的接收内容长度。

| 成员 | 语义 |
| --- | --- |
| 拷贝 / 拷贝赋值 / 移动赋值 | 删除。 |
| 移动构造 | 转移拥有的字段存储；源对象保留状态码与版本，字段为空。 |
| `status()` | 处理所依据的状态：收到的 `600..999` 按 `500` 处理（RFC 9110 §15）。类型见 [`"ruvia/http_status.h"`](#api-http-status-h)。 |
| `received_status()` | 收到的原始状态码，包括非法的 `600..999`。 |
| `content_length()` | 响应头声明的长度：HTTP/1 与 HTTP/3 取自合法的 `Content-Length` 字段，HTTP/2 取自流已接受的声明长度；没有声明时为 `std::nullopt`。HTTP/2 临时（`1xx`）响应头不设置该值。对 HEAD、`204`、`304` 等按规则无内容的响应，该值只是表示元数据；HTTP/1 中若此类响应的 `Content-Length` 不一致，则为 `std::nullopt`，不报错。 |
| `headers() const&` | 已解析字段块（`const http_header_block&`），保留线序与重复的元数据字段。`Content-Type` 不作为媒体类型解析、合并或替应用选择（即使语法非法）；`Content-Encoding` 同样保留而不解释 coding 列表语法，内容解码 API 独立于消息分帧校验它。右值重载删除。 |
| `header(name) const&` | 不区分大小写，第一条匹配行优先；右值重载删除。 |
| `unique_header(name) const&` | 不区分大小写的三态查找，用于不得择一的字段（`Location`、`Content-Type`）：两行及以上为 `repeated`；`found` 值借用本对象。右值重载删除。 |
| `take_headers() &&` | 把拥有的已解析字段转移给需要独立延长字段生存期、同时保留头元数据的消费者。 |

单值查找规则见 [接收字段单值查找统一规则](#api-http-header-h)。

## 6. 响应模型

本章描述服务端最终响应、临时响应、响应首部块、响应体表示与写计划、流式响应提交计划，以及跨协议响应头提交与规划错误枚举。HTTP/1 序列化见 [`"ruvia/http1_server_response.h"`](#api-http1-server-response-h)，HTTP/2、HTTP/3 提交见 [`"ruvia/http2_connection.h"`](#api-http2-connection-h)、[`"ruvia/http3_connection.h"`](#api-http3-connection-h)。

### 6.1 [`"ruvia/http_response.h"`](../ruvia-http/include/ruvia/http_response.h)
<a id="api-http-response-h"></a>

定义缓冲型最终响应 `http_response`（`200..599`，状态 + 首部块 + 一个正文表示）、`1xx` 临时响应头视图 `http_interim_response_head`，以及由专用 HTTP/1.1 升级规划器产出的拥有型 `101 Switching Protocols` 响应头 `http1_upgrade_response_head`。首部规则全部归属 [`"ruvia/http_response_headers.h"`](#api-http-response-headers-h)，正文表示类型与写计划归属 [`"ruvia/http_response_body.h"`](#api-http-response-body-h)；本头只把二者组合发布。

#### 6.1.1 `class http_response`

默认构造状态为 `http_status::ok`、空首部、空正文。不可复制；移动转移状态、首部与正文，源对象保留为空首部、空正文、可继续使用。移动赋值先由新值完整接管，再释放旧首部与旧正文资源（包括释放旧 [`http_external_body`](#api-http-response-body-h) 的 `payload_` 智能指针），资源析构中对源对象或本对象的重入写入得以保留。

状态与首部：

HTTP/1、HTTP/2、HTTP/3 写出器按请求方法校验最终状态。已知方法中，只有 `GET` / `HEAD` 可以生成 `304`，只有 `GET` 可以生成 `206` / `416`；例如 `POST` 的 `If-None-Match` 前提失败应答 `412`，不能应答 `304`。不匹配时返回 `http_response_head_error::invalid_message`。扩展方法由调用方按其定义选择状态，`QUERY` 支持与 `GET` 相同的条件和范围响应（[RFC 9110 §§9.3.3、13.1.2、14.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-9.3.3)，[RFC 10008 §§2.6、2.8](https://www.rfc-editor.org/rfc/rfc10008.html#section-2.6)）。

| 成员 | 语义 |
| --- | --- |
| `status(code)` | 只接受 `200..599`，否则抛 `std::invalid_argument`。`101` 由协议驱动用 `http1_upgrade_response_head` 处理，其他 `1xx` 用 `http_interim_response_head`。 |
| `206` | 单段须有已满足的 `Content-Range`；`bytes` 区间须匹配已知正文长度，总长可为 `*`。`multipart/byteranges` 须有合法 `boundary`，禁止顶层 `Content-Range`（RFC 9110 §15.3.7）。 |
| `416` | `Content-Range` 可省略，否则须为 `单位 */十进制总长`，总长与错误正文长度无关（§§14.4、15.5.17）。其他状态也检查字段语法，范围单位不能为 `none`。 |
| `401` / `407` / `405` | 分别须有 `WWW-Authenticate` 质询、`Proxy-Authenticate` 质询、`Allow`（可为空）。缺失或非法返回 `http_response_head_error::invalid_message`。 |
| [认证质询](https://www.rfc-editor.org/rfc/rfc9110.html#section-11.3) | 应用选择方案，后接可选的 `token68` 或参数列表。同名字段按线序合并，跨行引号内的逗号属于参数值。单个质询内参数名按 ASCII 忽略大小写判重。仅非 `401` 的 `WWW-Authenticate` 可单独发送空列表。本地生成时禁止空成员和参数 `=` 两侧空白；转发时忽略参数列表中的空成员，包括首个参数之前的空成员，但方案与参数列表之间仍须有空格。 |
| `headers() &` / `headers() const&` | 左值借用整个首部块（可变或只读），有效至本响应下一次首部变更或销毁；右值重载被删除，拒绝从临时响应取得悬垂引用。 |
| `take_headers() && noexcept` | 移交首部块，不复制字段字节；源首部为空，状态与正文不变。迭代器应从结果重新获取。 |
| `header(name) const&` / `unique_header(name) const&` | 按名称大小写不敏感首行查找或三态唯一查找，语义同 [`http_response_headers::header` / `unique_header`](#api-http-response-headers-h)；返回视图借用本响应。右值重载删除。 |
| 修改首部 | 见 [响应首部](#api-http-response-headers-h)。`clear_headers()`、`reserve_headers()` 对应 `clear()`、`reserve()`。`allow_methods(http_methods_view)` 先按枚举顺序写出已知方法，再按输入顺序追加扩展方法（非空 HTTP token，可借用当前首部存储）。 |
| `transfer_headers_from(source, mode)` | 按 `mode` 把 `source` 的应用首部复制进本响应，规则见 `http_response_headers::transfer_from`；`assign` 保留目的端 `Content-Type`。 |
| `commit_headers(staged) noexcept` | 发布一个由 `headers().clone()` 起始、在外部操作期间编辑的首部事务；发布不分配、不失败，`staged` 被置为空且独立。 |

正文观察（返回视图均借用本响应，有效至本响应正文被替换、移动或销毁；所有右值重载均删除）：

| 成员 | 语义 |
| --- | --- |
| `body()` / `body_bytes()` | 连续字节正文的文本视图（`std::string_view`）或字节视图（`std::span<const std::byte>`，同一存储）；分段正文和空正文返回空视图。 |
| `shared_body() const&` | 借用共享字节正文（包含共享的 `fixed_representation_body` 及零长度共享区间）；其他正文返回 `nullptr`。复制 `*response.shared_body()` 可独立保活，指针本身不延长寿命。 |
| `has_body()` / `body_size()` | 是否存在任意非空或显式正文表示（含零长度固定/外部/序列表示），以及表示总字节数（`std::uint64_t`）。 |
| `external_body() const&` | 单段不透明驱动正文时返回指向 [`http_external_body`](#api-http-response-body-h) 的借用指针，否则 `nullptr`（序列中的外部片段经 `body_segment()` 读取）。 |
| `has_external_body()` | 正文为单个 `external_body()` 或至少含一个外部片段的序列时为 `true`。 |
| `has_sequence_body()` | 显式设置了 [`response_body_sequence`](#api-response-body-sequence)，即使只有一段或没有片段也为 `true`。 |
| `has_segmented_body()` | 外部正文或显式序列，均须按 `body_segment()` 遍历（即使表示长度为零）。 |
| `has_fixed_representation()` | 外部正文、含外部片段的序列，或经 `fixed_representation_body()` 标记为预分帧固定表示的字节正文。Web 对固定表示和所有显式序列均不做动态内容编码。 |
| `has_head_metadata_only()` | 当前正文由 `mark_head_metadata_only()` 设置时为 `true`。 |
| `body_segment_count()` | 表示的存储片段数，不等于待发送字节数：空字节正文为 `0`；字节正文为 `1`；外部正文即使长度为零也为 `1`（保留不透明 `payload_`）；序列正文为其已追加片段总数。 |
| `body_segment(index) const&` | 返回第 `index` 个片段的 `http_response_body_segment_view`（字节片段由 `text()` / `bytes()` 读取，外部片段由 `is_external()` / `external()` 读取）；越界抛 `std::out_of_range`。 |

长度为零的外部片段仍然存在并保留其 `payload_` 供驱动完成校验或资源收尾，不能因写计划 `send_body() == false` 就忽略它；`send_body()` 只表示方法/状态允许且正文长度非零时需要传送 payload（见 [`http_buffered_response_write_plan`](#api-http-response-body-h)）。

`take_body_bytes() &&` 以 `outbound_bytes` 移出独占或共享正文（O(1)），静态正文则复制。`take_body() &&` 返回 `std::string`，仅独占字符串可直接移出，其他字节表示需复制。两者成功后清空正文、保留状态码及首部；分配失败时响应不变。分段正文（包括外部正文与纯内存序列）调用任一提取入口均抛 `std::logic_error`，不改变响应。

正文设置（每次设置都替换整个正文：先发布完整的新表示，再释放旧正文资源；旧资源析构中重入替换的结果保留。重新设置正文会清除 HEAD 元数据标记）：

| 成员 | 语义 |
| --- | --- |
| `body(outbound_bytes) noexcept` | 统一接收 [`outbound_bytes`](#api-outbound-bytes-h)：视图输入（`std::string_view`、`byte_view`、`const char*`）复制字节（分配失败在构造参数时抛出且响应不变），非 `const` 右值 `std::string&&`、`std::vector<std::byte>&&`、`outbound_bytes&&` 零拷贝直接接管，`shared_bytes` 零拷贝共享不可变区间；不标记为固定表示。 |
| `body(response_body_sequence&&) noexcept` | 移入定长组合正文，不拼接。序列的总长度用于分帧和 HEAD 元数据。 |
| `static_body(static_text) noexcept` / `static_body(static_bytes) noexcept` | 零拷贝借用经编译期检查的[静态文本或字节](#api-borrowed-text-h)；空输入得到空正文。 |
| `fixed_representation_body(std::string&&) noexcept` | 接管预分帧字节（如缓存静态文件、字节范围或 multipart byteranges 负载）。与 `body()` 的设置重载不同，即使为空也保持固定表示（`has_fixed_representation() == true`）。 |
| `fixed_representation_body(std::shared_ptr<const std::string> value)` | 保活完整的不可变缓冲，不复制字节；空字符串仍保留固定表示。指针为空或不持有所有权时抛 `std::invalid_argument`，响应不变。 |
| `external_body(http_external_body body)` | 挂载由驱动拥有的不透明正文（例如 `ruvia-web` 的文件切片），`ruvia-http` 仅以 `body.length_` 参与分帧并在响应销毁或替换前保活 `body.payload_`。`body.payload_` 为空时抛 `std::invalid_argument`，原响应不变。 |
| `mark_head_metadata_only() noexcept` | 把正文替换为仅描述 HEAD 所选表示的空正文：保留首部、释放原正文资源。序列化 HEAD 时保留显式 `Content-Length`（作为 GET 表示的长度）；未提供长度时不推断为零。标记随移动转移，不影响 GET 等其他方法的正文规则。 |

内容编码：

| 成员 | 语义 |
| --- | --- |
| `apply_content_encoding(coding)` | 用于流式编码：设置 `Content-Encoding`，移除 `Content-Length`。 |
| `replace_body_with_content_encoding(value, coding)` | 用于缓冲编码：原子替换正文为已编码字节 `value` 并更新编码相关元数据，设置新的 `Content-Length`。 |

两者共同规则：`coding` 须为非空 HTTP coding 列表，去除首尾 SP/HTAB 后存为字段值；非法时抛 `std::invalid_argument`，响应保持不变。成功时设置 `Content-Encoding`，把强 `ETag` 弱化为 `W/"..."`（RFC 9110 §8.8.3：编码表示与 identity 表示字节不同），丢弃不是带引号 entity-tag 的 `ETag`，并移除 `Accept-Ranges`（RFC 9110 §14.3）。编码同时改变内容和选定表示，因此移除原有的 `Content-Digest`、`Repr-Digest` 及旧字段 `Content-MD5`、`Digest`，不代算新摘要（RFC 9530 §§2–3）。

示例（见 [`examples/http_server.cpp`](../examples/http_server.cpp)）：

```cpp
ruvia::http_response response;
response.status(ruvia::http_status::non_authoritative_information);
response.header("X-Response-Remove", "drop");
response.body("response slot\n");
response.header("X-Response-Slot", "true", ruvia::http_response_header_mode::append);
response.remove_header("X-Response-Remove");
```

#### 6.1.2 `class http_interim_response_head`

不可变、无正文的 `1xx` 进度响应头视图（如 `100 Continue`、`103 Early Hints`），先于最终响应发送。构造时状态码须为 `1xx` 且不是 `101`：`101` 抛 `std::invalid_argument`（协议切换转移连接所有权，需要专用协议驱动经 `http1_upgrade_response_head` 处理），其他非 `1xx` 状态同样抛 `std::invalid_argument`。`headers` 为借用的 [`borrowed_http_headers`](#api-http-header-h)：首部元素及其字符串须在同步的 sans-I/O 提交调用期间保持稳定。`status()` / `headers()` 返回构造值。

#### 6.1.3 `class http1_upgrade_response_head`

拥有型、无正文的 HTTP/1.1 `101 Switching Protocols` 响应头，无公开构造函数，仅由专用协议升级规划器产出（[`prepare_http1_upgrade_response_head()`](#api-http1-server-response-h) 与 [`prepare_http1_connect_udp_response()`](#api-http-connect-udp-h)），并经 [`append_http1_response_head(const http1_upgrade_response_head&, ...)`](#api-http1-server-response-h) 序列化写出。泛型 `http_response` 因此始终保持严格最终响应（`200..599`）不变量。只可移动构造（不可复制、不可移动赋值）；`status()` 恒返回 `http_status::switching_protocols`（101），`headers()` 左值借用内部首部块（右值删除），`take_headers() &&` 移出首部块。

### 6.2 [`"ruvia/http_response_headers.h"`](../ruvia-http/include/ruvia/http_response_headers.h)
<a id="api-http-response-headers-h"></a>

响应首部块 `http_response_headers`：拥有描述符存储、已知字段索引、全部字段变更规则以及克隆事务。`http_response` 的首部操作都转发到这里。依赖 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)、[`"ruvia/http_content_length.h"`](#api-http-content-length-h)；`set_cookie_plan` 见 [`"ruvia/http_cookie.h"`](#api-http-cookie-h)。

#### 6.2.1 类型与选项

| 枚举成员 | 含义 |
| --- | --- |
| `http_response_header_mode::replace`（0） | 默认。替换同名字段：保留第一行位置写入新值，并折叠其余同名行。 |
| `http_response_header_mode::append`（1） | 追加一行同名字段；`Allow`、`Accept-Ranges` 等列表字段可保留多行（RFC 9110 §5.2）。提交时 `ETag` 须为单个实体标签；本地生成的 `Allow`、`Vary` 和 `Accept-Ranges` 按发送方 token 列表校验。转发或从 `304` 刷新的列表按接收方规则忽略空成员，但 `Accept-Ranges` 合并后仍须至少有一个单位；生成 `none` 时不能有其他成员或同名行（§§5.6.1、14.3、18.7）。生成 `Allow`、`Vary`、`Trailer`、`Accept`、`Accept-Encoding`、`Cache-Control`、`Content-Language` 时空列表只能单独一行。追加会产生空成员的 `Content-Language` 或以 `append` 写入单值字段（如 `Content-Type`、`Content-Length`、`Age`、`Expires`、`Retry-After`）时抛 `std::invalid_argument`；`Set-Cookie` 按区分大小写的 Cookie 名称替换或追加（见 `set_cookie`）。 |
| `http_response_header_transfer::merge`（0） | 合并：单值字段仅在目的端缺失时复制；以追加方式加入的多行字段按出现次数补齐；`Set-Cookie` 按 Cookie 名称替换或追加，来自接收端的同名行按原顺序全部保留。 |
| `http_response_header_transfer::assign`（1） | 赋值：源端 `Content-Type` 被跳过（保留目的端 `Content-Type`）；源端有 `Set-Cookie` 时先移除目的端全部 `Set-Cookie` 再写入源端的；其他单值字段覆盖目的端。 |
| `http_response_header_transfer::apply`（2） | 应用：单值字段（含 `Content-Type`）覆盖目的端；`Set-Cookie` 与 `merge` 相同，不清除目的端其他名称的 Cookie。 |
| `http_content_type::text_plain_utf8`（0） | `text/plain; charset=UTF-8`。 |
| `http_content_type::text_html_utf8`（1） | `text/html; charset=UTF-8`。 |
| `http_content_type::application_json`（2） | `application/json`。 |

提交响应时，新生成的 `Server` 与请求 `User-Agent` 使用相同的产品与注释语法（RFC 9110 §10.2.4）。`Accept` 和 `Accept-Encoding` 与请求使用相同的媒体范围、编码和权重语法；`Content-Language` 使用与请求相同的语言标签语法。`Date`、`Last-Modified` 和 `Expires` 必须使用 IMF-fixdate；`Age` 是非空十进制秒数，`Retry-After` 可用十进制秒数或 IMF-fixdate（RFC 9110 §§5.6.7、10.2.3、12.5，RFC 9111 §§5.1、5.3）。经代理转发或 `304` 刷新而保留的这些字段值不是新生成的值；应用替换后重新按发送方规则检查。

HTTP/1、HTTP/2、HTTP/3 写出本地生成的 `Last-Modified` 时，如果它晚于显式或自动生成的 `Date`，线上使用该 `Date` 对应的 IMF-fixdate（RFC 9110 §§5.6.7、8.8.2.1）。转发的 `Date` 保留原文；缺失或无法解析时保持原校验器。此处理不改动响应对象，也不改写转发或缓存刷新保留的 `Last-Modified`。

提交新生成的 `Cache-Control` 时，已知指令须用于其定义的请求或响应方向；`max-age`、`s-maxage`、`stale-if-error`、`stale-while-revalidate` 必须使用不加引号的十进制秒数；`no-store`、`immutable` 等不接受参数。响应 `private` 和 `no-cache` 的字段名列表即使只有一项也须加引号，如 `private="Set-Cookie"`。接收仍兼容单个未加引号的字段名。原样转发和 `304` 刷新保留收到的语法，应用替换后重新检查（RFC 9111 §5.2、RFC 5861 §§3–4、RFC 8246 §2）。

本地生成的 `Set-Cookie` 按 [RFC 10025 §4.1.1](https://www.rfc-editor.org/rfc/rfc10025.html#section-4.1.1) 校验：名称须为非空 token，值须符合 `cookie-value`，属性名大小写不敏感且不得重复。原始字段也不能写 `Max-Age=0`；删除请使用过去的 `Expires` 或 `cookie_options.max_age_ = 0s`。同一响应中按区分大小写的完整 Cookie 名称替换；临时响应和 WebSocket 握手的借用字段无法替换，因此拒绝重名。代理转发、`304` 刷新保留收到的各行及其顺序，不做逗号合并。

直接设置 `Set-Cookie` 与 `set_cookie_plan` 遵循相同的存储约束：名称和值合计最多 4096 字节，每个属性值最多 1024 字节。`SameSite=None`、`Partitioned`、`__Secure-` 和 `__Host-` 均要求 `Secure`；`__Host-` 还要求显式 `Path=/` 且无 `Domain`。前缀按 ASCII 大小写不敏感比较，属性顺序不限。

新生成的 `Location` 和 `Content-Location` 在写入字段时校验 URI 引用：只有 `Location` 允许片段，但 `ws` / `wss` URI 连空片段 `#` 也不允许。HTTP(S)、WS(S) 和 `//` 引用不得带用户信息或空主机（RFC 9110 §§4.2、8.7、10.2.2，[RFC 6455 §3](https://www.rfc-editor.org/rfc/rfc6455.html#section-3)）。`file` URI 要求绝对路径，不接受用户信息、端口或查询（[RFC 8089 §2](https://www.rfc-editor.org/rfc/rfc8089.html#section-2)）。两者和 `Capsule-Protocol` 均不允许 `append`。`Capsule-Protocol` 写入时检查布尔项，提交时检查响应状态。

新生成的 `Content-Disposition` 是响应单值字段，不允许 `append` 或被 `Connection` 提名。处置类型为 token；本库最多接受 64 个参数，参数名不区分大小写、不得重复，等号两侧可有空白。`filename` 和 `filename*` 可并存，如 `attachment; filename="EURO rates"; filename*=UTF-8''%E2%82%AC%20rates`。`filename*` 须使用 UTF-8 和合法的百分号编码，可在两个单引号间指定语言标签，不得用双引号包裹。转发或从 `304` 刷新的值不按新生成语法重写；multipart 的 part 首部另有规则（[RFC 6266 §§3–4](https://www.rfc-editor.org/rfc/rfc6266.html#section-4.1)、[RFC 8187 §3.2.1](https://www.rfc-editor.org/rfc/rfc8187.html#section-3.2.1)）。

生成 `Content-Disposition`、`Link` 和 `Alt-Svc` 时，引号内只允许转义双引号和反斜杠。例如写 `title="a,b"`，不要写 `title="a\,b"`。此限制不用于原样转发（[RFC 9110 §5.6.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.4)）。

`http_content_type` 的字段行是库常量：设置时共享静态描述符，不分配也不重新做语法校验；非法枚举值抛 `std::invalid_argument`。

`http_response_header` 是首部块中一行的只读描述符（可平凡复制，不超过 24 字节），只能从 `http_response_headers` 迭代获得，不能由用户构造。`name()` / `value()` 借用首部块存储，有效至该块下一次变更、移动或销毁。

#### 6.2.2 `class http_response_headers`

默认构造独立空首部块。移动构造转移全部描述符与已知字段索引，源块保持可用、独立且为空。复制与（移动）赋值被删除；把编辑后的克隆写回响应使用 `http_response::commit_headers`。

读取（迭代器与视图借用本块，有效至下一次变更、移动或销毁；右值重载全部删除以拒绝临时块）：

| 成员 | 语义 |
| --- | --- |
| `begin` / `end` / `cbegin` / `cend` | 按插入顺序遍历 `http_response_header`。 |
| `size()` / `empty()` | 字段行数 / 是否无字段。 |
| `header(name) const&` / `unique_header(name) const&` | 大小写不敏感查找第一行的值或三态唯一查找；右值重载删除。 |

`Allow` 使用统一方法集合。`http_methods` 拥有扩展 token，`add()` 接受已知枚举或区分大小写的 token，重复添加同一方法只保留一次。非法 token 或 `http_known_method::unknown` 抛 `std::invalid_argument`。`http_methods_view` 可借用集合左值，也能直接引用路由已有的 `{mask, extensions}`；扩展列表和文本需保持有效，修改集合后重新取视图。用 `contains()` 检查单个方法，用 `known_mask()` 和 `extensions()` 分别读取已知位与扩展项。

```cpp
ruvia::http_methods methods;
methods.add(ruvia::http_known_method::get);
methods.add("PROPFIND");
response.allow_methods(methods);
```

变更（输入可以借用当前首部存储；变更后须刷新先前取得的视图。除注明外，失败时抛异常且首部块不变）：

| 成员 | 语义 |
| --- | --- |
| `header(key, value, mode = replace)` | 复制调用方的名称和值，或复用内容相同的库常量；不保留调用方视图。校验字段名、字段值及已知字段的发送方语义（如 `Connection`、`Upgrade`、`Via`，以及响应禁止的 `TE`）；`Connection` 不得提名 `Via`、`Priority`、`Early-Data`、`Content-Digest`、`Repr-Digest`、`Content-Language`、`Content-Location`、`WWW-Authenticate`、`Authentication-Info` 等端到端字段。非法字段或模式抛 `std::invalid_argument`。默认 `replace`，`mode == append` 时追加（见 `http_response_header_mode`）；超出描述符可表示长度抛 `std::length_error`。 |
| `Authentication-Info`、`Proxy-Authentication-Info` | 仅用于响应。新生成时是认证参数列表，不带方案名；值为 token 或带引号字符串，`=` 两侧不留空白，如 `nextnonce="one,two", qop=auth`。空列表须单独成行；原样转发不重写 `Authentication-Info`（RFC 9110 §§11.6.3、11.7.3）。 |
| `Alt-Svc` | 生成[替代服务通告](#api-http-alt-svc-h)时，`clear` 必须独占整个字段，不能与其他值或同名行并存。`Connection` 不得提名 `Alt-Svc` 或 `Alt-Used`。 |
| `Link` | 每项形如 `</a,b>; rel="next alternate"; hreflang=en`。尖括号和引号内的逗号不是列表分隔符。`rel` 必须且只能出现一次，可用空格分隔多个关系名或带方案的扩展 URI。为避免上下文歧义，Ruvia 生成每项时只允许一个 `anchor`，可省略。`hreflang` 可重复，`media`、`title`、`title*`、`type` 各至多一次；`title*` 用 UTF-8 扩展值。允许无值的扩展参数。媒体查询的含义和扩展参数语义由应用解释。不得用 `Connection` 提名 `Link`（[RFC 8288 §3](https://www.rfc-editor.org/rfc/rfc8288.html#section-3)）。 |
| [CORS 响应字段](https://fetch.spec.whatwg.org/#http-new-header-syntax) | 发送时 `Access-Control-Allow-Origin` 只能是单个序列化来源、`null` 或 `*`，`Access-Control-Allow-Credentials` 只接受小写 `true`，`Access-Control-Max-Age` 为非负十进制秒数。`Access-Control-Allow-Methods`、`Access-Control-Allow-Headers` 和 `Access-Control-Expose-Headers` 可单独为空，不得生成空成员。转发不重写收到的值。 |
| `CDN-Cache-Control` | 只在响应首部生成，不能由 `Connection` 提名。使用非空结构化字典，秒数为非负整数，无参数指令只写键名，`private` / `no-cache` 可用字符串列出字段名，如 `max-age=60, private="Set-Cookie"`（[RFC 9213 §§2.1、3](https://www.rfc-editor.org/rfc/rfc9213.html#section-2.1)）。 |
| `Priority`、摘要与摘要偏好 | 新生成的值遵循[与请求相同的字典类型约束](#api-http-request-head-view-h)。转发已接收的元数据不按生成规则重写。 |
| `Accept-Patch`、`Accept-Query` | 只在响应首部生成，不能由 `Connection` 提名。`Accept-Patch` 列出至少一种具体媒体类型，声明支持的 multipart 类型时不必指定某次传输的 `boundary`（[RFC 5789 §3.1](https://www.rfc-editor.org/rfc/rfc5789.html#section-3.1)）。`Accept-Query` 是结构化列表，成员是无参数的媒体范围（允许 `*/*`、`type/*`），成员与参数值均用 Token 或 String，如 `"application/jsonpath", application/sql;charset="UTF-8"`。空列表应省略整个字段；发送时禁止 `Accept` 保留的 `q` 参数，即使值加引号（[RFC 10008 §3](https://www.rfc-editor.org/rfc/rfc10008.html#section-3)、[RFC 9110 §12.5.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-12.5.1)）。 |
| `content_type(type)` | 以库常量替换 `Content-Type`。 |
| `remove_header(key)` | `noexcept` 删除所有同名行；字段名非法、超长或不存在时均静默无操作。匹配键的存储保留到描述符表截短与索引重建完成之后。 |
| `clear()` | 清空全部字段行与已知字段位掩码，不释放已分配描述符容量。 |
| `set_cookie(plan)` | 追加 `Set-Cookie`；若已有同名 Cookie，在首个位置替换并删除其余同名行。比较包含前缀的完整线路名称，区分大小写，与 `Domain`、`Path`、`Partitioned` 无关（RFC 10025 §4.1.1）。 |
| `allow_methods(http_methods_view methods)` | 写出 `Allow`，规则见 [6.1.1](#api-http-response-h)；扩展方法非 token 时抛 `std::invalid_argument`。 |
| `content_range(range)` | 按 `http_content_range_spec{.offset_, .length_, .total_}` 写出 `Content-Range: bytes offset-(offset+length-1)/total`。`length_ == 0` 或范围超出 `total_` 时抛 `std::logic_error`。 |
| `content_range_unsatisfied(total)` | 写出 `416` 用的 `Content-Range: bytes */total`。 |
| `add_vary_token(token)` | 把一个字段名 token 或 `*` 合并进 `Vary`：跨行去重（大小写不敏感），已含该成员或已有通配 `*` 时不变且不分配；新增 `*` 复用静态描述符。合并直接写入最终字段存储，完成前保留旧字段，因此 `token` 可借用当前首部、分配失败后可重试。非法 token 抛 `std::invalid_argument`，超长抛 `std::length_error`。 |
| `reserve(count)` | 预留至少 `count` 个字段行；容量足够时不分配。扩容先切换到新描述符表再释放旧表，不复制字段字节；分配失败保留原表。 |
| `transfer_from(source, mode)` | 按 `http_response_header_transfer` 规则复制字段。仅接受 `merge` / `assign` / `apply`，其他值抛 `std::invalid_argument`（即使源为空或为自身）。合法模式下向自身转移不改变顺序或行数。追加字段按大小写无关的名称与逐字节相同的值逐次配对，缺少的行按源顺序补齐。库常量共享，源与目标可独立修改。失败时本块、已有迭代器及视图均不变。 |
| `clone(additional_headers = 0) const` | 生成独立副本并为额外 `additional_headers` 个字段预留；库常量共享，拥有字节被复制。字段总数无法容纳时在克隆前抛 `std::length_error`。克隆可用作首部事务，编辑后以 `http_response::commit_headers` 无分配发布。 |

```cpp
auto staged = response.headers().clone(1);
staged.header("Cache-Control", "no-store");
// …可能失败的外部操作…
response.commit_headers(std::move(staged));   // 不分配、不失败；staged 变为空
```

### 6.3 [`"ruvia/http_response_body.h"`](../ruvia-http/include/ruvia/http_response_body.h)
<a id="api-http-response-body-h"></a>

响应体的公开词汇：不透明驱动所有正文 `http_external_body` 及其借用片段 `http_external_body_segment`、正文片段视图 `http_response_body_segment_view`、定长组合正文序列 `response_body_sequence`，以及由“请求方法 × 响应状态”决定的正文计划与缓冲写计划（HEAD / `1xx` / `204` / `205` / `304` / CONNECT 规则的唯一定义处）。`ruvia-http` 不含操作系统路径或文件描述符类型，静态文件发送等 OS 绑定表示由 [`ruvia-web`](ruvia-web.md) 通过 `http_external_body` 承载。正文存储本身是未公开的实现类型，只能通过 [`http_response`](#api-http-response-h) 的成员设置与观察。

#### 6.3.1 `struct http_external_body`、`struct http_external_body_segment` 与 `class http_response_body_segment_view`

- `http_external_body`：不透明的驱动所有正文（例如 `ruvia-web` 构造的文件切片）。`ruvia-http` 仅使用 `length_` 计算 `Content-Length`、Range、HEAD 与 `multipart/byteranges` 分帧，并在所属响应或序列销毁/替换前保活 `payload_`。
- `http_external_body_segment`：单段外部正文的借用视图（`length_` 与借用指针 `payload_`），仅在所属响应或序列存活且未被修改期间有效。
- `http_response_body_segment_view`：借用序列或响应中的片段。外部片段的 `is_external()` 为 `true`，`external()` 返回指向视图内 `http_external_body_segment` 的指针（`const&& = delete`），`text()` 与 `bytes()` 为空。字节片段的 `external()` 为空，`text()` 返回 `std::string_view`、`bytes()` 返回对应的 `byte_view`。仅共享字节片段的 `shared()` 非空；复制 `*segment.shared()` 可独立保活。追加片段、移动、替换或销毁所有者后须重新取视图。

<a id="api-response-body-sequence"></a>

**`class response_body_sequence final`**：固定长度、按追加顺序发送的正文。默认构造为空，不可复制；移动构造和赋值为 `noexcept`，移后为空且可重用。

| 成员 | 语义 |
| --- | --- |
| `void append(outbound_bytes bytes)` | 复制借用输入、接管独占右值或共用不可变区间。忽略空字节段。 |
| `void append_shared(shared_bytes snapshot, std::size_t offset, std::size_t count)` | 保活 `snapshot` 中从 `offset` 开始的 `count` 个字节，不复制正文。可直接传 `std::shared_ptr<const std::string>` 或 `std::shared_ptr<const std::vector<std::byte>>`。越界抛 `std::invalid_argument`，合法空区间不产生片段。 |
| `void append_external(http_external_body external)` | 追加一段由驱动拥有的不透明外部正文并计入总长度；即使 `length_ == 0` 仍保留片段与 `payload_`。`external.payload_` 为空抛 `std::invalid_argument`。 |
| `std::uint64_t size() const noexcept` / `std::size_t segment_count() const noexcept` / `bool has_external() const noexcept` | 正文总字节数（不含协议分帧）/ 片段数 / 是否包含至少一个外部片段。 |
| `http_response_body_segment_view segment(std::size_t index) const&` | 从零开始，越界抛 `std::out_of_range`；删除 `const&&`。 |

追加导致总长度超出 `std::uint64_t` 抛 `std::length_error`；追加失败不改变已有片段。序列不自动插入分隔符、不生成 Range 元数据，不能用作升级或隧道握手正文。外部片段的解释与传输发送由驱动完成，见 [Web 发送接口](ruvia-web.md#api-response-send-h)。

```cpp
ruvia::http_response render(ruvia::buffered_context& c, const ruvia::shared_bytes& snapshot,
                            std::size_t split, std::string proxies) {
    ruvia::response_body_sequence body;
    body.append_shared(snapshot, 0, split);
    body.append(std::move(proxies));
    body.append_shared(snapshot, split, snapshot.size() - split);
    return c.response_body(std::move(body));
}
```

普通响应按总字节数生成 `Content-Length`，不需要先拼成整块字符串。Web 驱动持有片段直到发送完成或取消；HTTP/1 可以聚集写入相邻内存段，部分写入从未发送处继续。TLS 加密和协议分帧仍可能复制字节。

#### 6.3.2 正文计划与缓冲写计划

`http_response_content_semantics`（按以下顺序判定）：

| 成员 | 条件与含义 |
| --- | --- |
| `informational`（0） | 状态为 `1xx` 且不是 `101`：临时响应，无内容。 |
| `protocol_switch`（1） | `101 Switching Protocols`：连接移交给新协议。 |
| `connect_tunnel`（2） | 请求方法为 `CONNECT` 且状态为 `2xx`：之后是隧道字节，不是消息内容（RFC 9110 §9.3.6）。 |
| `without_content`（3） | 请求方法为 `HEAD`，或状态为 `204` / `304`：响应不携带内容。 |
| `with_content`（4） | 其余情形（包括 `205`，其正文由 `status_allows_body()` 另行禁止）。 |

`plan_http_response_body(method, status)` 是所有协议共用的唯一正文规则；`http_response_body_plan` 只能由它构造，各访问器返回：

| 访问器 | 规则 |
| --- | --- |
| `request_method()` / `response_status()` / `content_semantics()` | 规划输入与上表分类。 |
| `status_allows_body()` | 状态不是 `1xx`、`204`、`205`、`304`。 |
| `body_suppressed()` | `!status_allows_body()`，或分类不是 `with_content`（即 HEAD、CONNECT 2xx 也抑制正文）。 |
| `auto_content_length_allowed()` | 非 CONNECT 隧道，且状态允许正文或为 `205`（RFC 9110 §15.3.6 允许 `205` 以 `Content-Length: 0` 表明无内容）。 |
| `explicit_content_length_allowed()` | 非 CONNECT 隧道，且状态允许正文或为 `304`（`304` 可携带所选表示的长度）。HEAD 在此为 `true`：显式长度描述 GET 表示，配合 `mark_head_metadata_only()` 保留。 |
| `transfer_encoding_allowed()` | 非 CONNECT 隧道且状态允许正文。 |
| `buffered_representation_length(response)` | 状态不允许正文或为 CONNECT 隧道时为 `0`，否则为响应正文表示的字节长度（外部正文为 `length_`，序列为各段总长）。 |

`plan_buffered_http_response_write(method, response)` 为缓冲响应捕获正文计划与规划时的表示长度：

| 成员 | 语义 |
| --- | --- |
| `content_length()` | 规划时的 `buffered_representation_length(response)`。 |
| `send_body()` | `!body_plan().body_suppressed() && content_length() != 0`：是否需要传送 payload 字节。为 `false` 时仍可能存在零长度外部片段需要驱动处理（见 [6.1.1](#api-http-response-h)）。 |
| `matches_response(response)` | 判断 `response` 的状态和当前表示长度是否仍与快照一致；不比较表示的内容或其他字段。 |

### 6.4 [`"ruvia/http_response_stream.h"`](../ruvia-http/include/ruvia/http_response_stream.h)
<a id="api-http-response-stream-h"></a>

流式响应（先提交响应头、再逐段写正文、最后可选 Trailer）在协议无关层面的规划：响应 Trailer 校验、分帧选择、Trailer 意图、头提交计划与规范化后的响应头。HTTP/1 写出见 [`"ruvia/http1_server_response.h"`](#api-http1-server-response-h)；Web 层流式写入器见 [ruvia-web](ruvia-web.md)。

#### 6.4.1 响应 Trailer

`http_response_trailer_section` 默认构造表示已校验的空 Trailer 段（`empty() == true`）；非空凭证只能由 `validate_http_response_trailers` 按共享的响应 Trailer 规则校验整个终止字段段后返回，不合法时抛 `std::invalid_argument`。字段描述符及其引用的名字和值须保持有效且不变，直到协议消费完毕。两个 `= delete` 重载在编译期拒绝拥有元素的右值临时容器（如临时 `std::vector<http_header_view>`）与 `initializer_list`，因为它们会在凭证使用前销毁。`fields()` 返回校验过的字段，`empty()` 表示零字段。

默认 `sender` 校验新生成的值。仅在原样转发收到的字段时用 `recipient`，允许收到的列表空成员和认证参数空白，仍检查名称、值字节、禁用字段、字段节预算和跨行约束。`Via` 不得置于尾段。只有认证方案明确允许时，才可把 `Authentication-Info` 或 `Proxy-Authentication-Info` 放入响应尾段；调用方负责核对方案（RFC 9110 §§6.5.1、11.6.3、11.7.3）。

`has_etag()` 表示尾段含一个合法的实体标签。`ETag` 不得在同一消息中重复。`Accept-Ranges` 可用单独的 `none`，也可用非空范围单位列表，后者可分多行（RFC 9110 §§5.3、6.5.2、8.8.3、14.3）。HTTP/2、HTTP/3 的 `finish_response` 在首部与尾段均含 `ETag` 时返回 `invalid_message`，发送半边仍可用。直接使用无状态 HTTP/1 分块写出函数时，由调用方对照已发首部检查；Web 驱动会自动检查。

#### 6.4.2 分帧、Trailer 意图与头后阶段

`http_multiplexed_frames` 表示 HTTP/2（RFC 9113 §8.1）与 HTTP/3（RFC 9114 §4.1）以 DATA 帧界定内容、以尾随 HEADERS 帧携带 Trailer；它是无状态标签，任意两个值相等。

`http_response_stream_framing` 描述流式正文如何定界，HTTP/1 取 [`http1_framing_kind`](#api-http1-connection-plan-h) 之一：

- `chunked`：HTTP/1.1 默认。
- `close_delimited`：用于 HTTP/1.0。RFC 9112 §6.1 规定服务器不得向未表明 HTTP/1.1 的客户端发送 `Transfer-Encoding`，因此以关闭连接定界（RFC 9112 §6.3）；流同时声明 `Connection: close`，会话在结束后关闭套接字。
- `known_length`：响应自身声明的合法 `Content-Length` 且无 `Transfer-Encoding`（RFC 9112 §6.3），在 HTTP/1.1 与 HTTP/1.0 上都可定界并保持连接可复用。仅在头提交时选择，不由规划产生。

| 枚举成员 | 含义 |
| --- | --- |
| `http_response_trailer_intent::none`（0） | 本次头提交不预留终止 Trailer 段。 |
| `http_response_trailer_intent::present`（1） | 本次头提交承诺在正文后发送 Trailer 段。 |
| `http_response_stream_head_disposition::body_open`（0） | 初始响应头提交后正文开放，可写正文。 |
| `http_response_stream_head_disposition::message_ended`（1） | 正文被抑制（HEAD / `304` 等），消息在初始头处结束，Trailer 被丢弃。 |

Trailer 段是终止消息元数据，不是可独立排队的旁路；Trailer 是接收方可丢弃的可选元数据（RFC 9110 §6.5），因此无法携带它的分帧（HTTP/1.0 close-delimited、known length、正文被抑制）直接丢弃，只有永不携带内容的状态在头之前拒绝该意图。`response_trailer_intent(section)`：空段返回 `none`，否则 `present`——空段不是“未决定”，而是“不发送”的决定，必须在任何正文字节发出前由头声明。

#### 6.4.3 `class http_response_stream_commit_plan`

`plan_http_response_stream_commit` 以 `plan_http_response_body(request_method, response_status)` 得到正文计划并记录分帧与 Trailer 意图；全部派生事实都由 `body_plan()` 计算，不保存第二份状态码规则。

| 成员 | 语义 |
| --- | --- |
| `framing()` / `body_plan()` | 规划输入的分帧与 [正文计划](#api-http-response-body-h)。 |
| `trailers_available()` | 正文未被抑制，且分帧为 HTTP/1 `chunked`（RFC 9112 §7.1.2 要求 chunked 才能携带 Trailer）或多路复用帧。 |
| `head_disposition()` | 正文被抑制时 `message_ended`，否则 `body_open`。 |
| `status_permits_trailers()` | `body_plan().status_allows_body()`：`1xx`/`204`/`205`/`304` 没有可被 Trailer 终止的消息体。 |
| `trailer_intent_allowed()` | 未声明 `present`，或状态允许 Trailer。为 `false` 表示处理器错误（向不可能有内容的状态请求 Trailer）；其他不可用分帧只丢弃 Trailer。 |

#### 6.4.4 `class http_response_stream_head`

`prepare_http_response_stream_head` 接管 `response`，把初始响应元数据规范化为与 `commit_plan` 一致，成功时返回持有二者的 `http_response_stream_head`（只能由该函数构造）。应用设置的 `Transfer-Encoding` 必须恰好是 `chunked` coding（忽略 OWS 与 ASCII 大小写），它只是提示，由框架写出器替换为自身分帧；响应状态与 `commit_plan` 不一致时在响应变更前返回 `http_response_head_error::response_plan_mismatch`，Trailer 意图、`Transfer-Encoding`、响应元数据或状态必需字段非法时返回 `http_response_head_error::invalid_message`（见 [`"ruvia/http_response_head_error.h"`](#api-http-response-head-error-h)）。`206` 只按写出器保留的长度检查字节区间，不把未知长度当作零，也不使用将被分帧覆盖的 `Content-Length`。

正文开放时，`no_content` 不能定界流，`known_length` 必须有显式 `Content-Length`（零也须声明）；不满足时返回 `response_plan_mismatch`。保留的 `Content-Length` 非法时返回 `invalid_message`，包括 HEAD 和 `304` 的表示长度。多路复用帧不允许连接专用字段。

准备结果反映最终写出的长度：`204` 移除 `Content-Length`，`205` 将长度归零，保留的相同重复长度归并为单值。

`response()`（仅只读 `const http_response&` 以守护已校验不变量）与 `commit_plan()` 借用本对象，右值重载删除；需要转移所有权时经 `take_response() &&` 零复制移出规范化后的 `http_response`。

### 6.5 [`"ruvia/http_response_head_error.h"`](../ruvia-http/include/ruvia/http_response_head_error.h)
<a id="api-http-response-head-error-h"></a>

HTTP/1、HTTP/2、HTTP/3 与流式响应共享的响应头规划和提交错误。无条件安装；仅依赖标准库 `<cstdint>`。

| 值 | 适用协议 | 含义 |
| --- | --- | --- |
| `closed` | 多路复用 | 流已不存在或连接已失败 |
| `invalid_state` | 共有 | 已提交过最终响应头，或角色/流无法接受 |
| `invalid_message` | 共有 | 响应无法表示（连接专用字段、非最终状态码、非法 `Content-Length` 或 `Transfer-Encoding`、超出字段节上限等） |
| `response_plan_mismatch` | 接收外部计划的接口 | 调用方给出的计划不描述此响应；HTTP/2、HTTP/3 在流上直接生成计划，不返回此错误 |
| `peer_stream_limit_reached` | 仅 HTTP/2 | 推送流的首个响应头（含 1xx）在对端 `SETTINGS_MAX_CONCURRENT_STREAMS` 下没有空位（RFC 9113 §8.4） |

## 7. 内容编码、Multipart 与 SSE

### 7.1 [`"ruvia/http_content_coding.h"`](../ruvia-http/include/ruvia/http_content_coding.h)
<a id="api-http-content-coding-h"></a>

内容编码与传输编码共用的唯一 coding 模型、有界编码栈、接收方 `Content-Encoding` 解析，以及动态压缩/预压缩的媒体类型可压缩性判定。依赖 [`"ruvia/http_header_views.h"`](#api-http-header-views-h)、[`"ruvia/http_status.h"`](#api-http-status-h)、[`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)。响应编码协商（`Accept-Encoding`）见 [`"ruvia/http_content_negotiation.h"`](#api-http-content-negotiation-h)。

#### 7.1.1 coding 与编码栈

| `http_content_coding` | token | 规范 |
| --- | --- | --- |
| `identity`（0） | `identity` | 无编码。 |
| `gzip`（1） | `gzip`（接收时 `x-gzip` 等同，RFC 9110 §8.4.1.3） | RFC 1952。 |
| `deflate`（2） | `deflate` | zlib 封装格式（RFC 1950，内含 RFC 1951 deflate 数据）；编码输出 zlib 头，解码要求 zlib 头，不接受 raw deflate 流。 |
| `brotli`（3） | `br` | RFC 7932。 |
| `zstd`（4） | `zstd` | RFC 8878，窗口受 RFC 9659 的 HTTP 上限（8 MiB）约束。 |

| 符号 | 语义 |
| --- | --- |
| `http_content_coding_token(c)` | 上表 token。 |
| `parse_http_content_coding_token(token)` | 调用方先去除首尾 OWS。匹配不区分大小写；`x-gzip` 为 `gzip`；空或其他 token 返回 `std::nullopt`。 |
| `max_content_codings` | `8`。编码栈深度上限，防止对端构造无界解码级数：更长的 `Content-Encoding` 栈报告为不支持，更长的 `Transfer-Encoding` 栈被拒绝。 |
| `is_http_transfer_coding(c)` | 本库支持的压缩传输编码为 `gzip`（含 `x-gzip`）和 `deflate`，不支持 RFC 9112 §7.2 另列的 `compress`（含 `x-compress`）。`br`、`zstd` 只用作内容编码。 |
| `is_http_gzip_coding_token(token)` | 已修剪 token 是否为 `gzip` 或 `x-gzip`（大小写不敏感）。 |
| `http_supported_request_content_codings()` | 请求正文可解码的编码，以 `Accept-Encoding` 字段值形式给出：`"gzip, deflate, br, zstd"`。 |

`http_content_codings` 是内容编码与传输编码共用的有界内联编码栈，按应用顺序存放；不持有内存资源，因此解析得到的分帧计划可以比其来源首部存储活得更久。`push_back` 在已有 `max_content_codings` 项时抛 `std::length_error`。`data` / `begin` / `end` / `operator[]` 借用本对象（`operator[]` 不检查下标），右值重载均删除。

`http_content_decode_error` 描述内容编码与传输编码解码共同的数据错误：

| 成员 | 含义 |
| --- | --- |
| `unsupported_coding`（0） | 当前构建缺少该内容编码的编解码器（仅用于内容编码）。 |
| `invalid_content` | 编码数据损坏、截断或带有不允许的尾随字节。 |
| `decoded_size_exceeded` | 解码结果（或任一中间表示、或解码器声明所需的工作内存）超过调用方上限。 |

#### 7.1.2 `Content-Encoding` 字段解析

本地生成请求或响应时，未编码的内容应省略 `Content-Encoding`，不能把 `identity` 单独或混在编码列表里发送（[RFC 9110 §8.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-8.4)）。接收和原样转发仍兼容 `identity`；`Accept-Encoding` 中仍可用它协商未编码的内容。

本地生成 `Content-Encoding` 或 `Accept-Encoding` 时使用 `gzip`、`compress`，不接受 [IANA 已弃用的别名](https://www.iana.org/assignments/http-parameters/content-coding.csv) `x-gzip`、`x-compress`。接收时按对应的标准名称协商，转发时保留原拼写。识别别名不代表支持解码 `compress`。

HTTP/1.1 客户端在 `TE` 中只声明 `trailers` 或可解码的 `gzip`、`deflate`，不生成 `x-gzip`。接收 `TE` 时，权重与 `Accept-Encoding` 一样兼容等号两侧空白、带引号的数字、省略前导零和千分位后的补零；仍拒绝重复权重、越界值和无法精确表示的权重。此规则不适用于 `Transfer-Encoding`。

`http_content_coding_field_result` 是三态之一（只能由解析函数产生，可复制/移动构造、不可赋值）：

| 状态 | 观察 | 含义 |
| --- | --- | --- |
| 可解码栈 | `supported() == true`（`static_cast<bool>(result) == true`，即 `unsupported() == nullptr && invalid() == nullptr`）；`codings()` 按应用顺序列出（空 span 即 identity） | 本库可解码的编码栈。 |
| 不支持 | `unsupported() != nullptr`，`codings()` 为空 | 语法合法但含不支持的 coding，或栈深超过 `max_content_codings`（`depth_exceeded() == true`）。`status()` 为 `415 Unsupported Media Type`。 |
| 非法 | `invalid() != nullptr`，`codings()` 为空 | 字段语法错误；`status()` 为 `400 Bad Request`。 |

必须先检查 `invalid()` / `unsupported()` 再使用 `codings()`：错误状态下的空 span 不表示 identity。所有观察器借用结果对象，右值重载删除。`http_unsupported_content_coding` 默认构造的 `depth_exceeded()` 为 `false`。

| 函数 | 语义 |
| --- | --- |
| `parse_http_content_coding(value)` | 按接收方列表规则解析一个逻辑 `Content-Encoding` 字段值；空成员被忽略，空值即 identity。 |
| `parse_http_content_coding_headers(headers)` | 把 [`http_header_range_view`](#api-http-header-h) 中所有 `Content-Encoding` 行折叠为一个接收方判定；无字段或只有空成员即 identity。 |
| `parse_http_request_content_coding(request)` | 使用解析器已分类的首部描述符读取已解析请求的 `Content-Encoding`，不重新扫描线上名称；请求接纳阶段不解释该字段。 |
| `is_http_media_type_compressible(content_type)` | 动态响应压缩与静态预压缩共用的白名单：`text/*`、`+json`、`+xml` 后缀以及常见文本、字体、wasm、图标媒体类型为 `true`；名称含 zip 容器的类型为 `false`。 |

### 7.2 [`"ruvia/http_content_codec.h"`](../ruvia-http/include/ruvia/http_content_codec.h)
<a id="api-http-content-codec-h"></a>

整段缓冲编解码门面、唯一的内容编码器（整段与增量）、唯一的单层流式内容解码器、多层内容解码入口 `decode_content_layers` 与流式解码器 `http_content_coding_stack_decoder`，以及编解码器内部故障异常。`ruvia-http` 不内置跨请求编码器池（每 worker 编码器池与压缩预算策略归属 [`ruvia-web`](ruvia-web.md)）。

#### 7.2.1 异常、选项与整段门面

错误分层：

- `http_content_codec_error`：编解码器无法运行（原生状态无法创建或重置、库报告内部错误）。它是内部故障，从不描述表示本身；编码、解码、增量编码器与传输解码器统一抛出它。分配异常保留原类型（`std::bad_alloc` 等）。
- `http_content_decode_error`（值）：表示本身的数据错误，见 [7.1.1](#api-http-content-coding-h)。
- `http_content_encode_error::encoded_size_exceeded`（值）：编码输出会超出 `max_encoded_bytes_`，属正常结果。

三个选项结构是本头唯一的上限与内存配置来源：

| 字段 | 默认 | 契约 |
| --- | --- | --- |
| `http_content_encode_options::max_encoded_bytes_` | `default_max_buffered_body_bytes`（16 MiB） | 一个完整表示的精确编码输出上限；会超出时编码返回 `tl::unexpected(http_content_encode_error::encoded_size_exceeded)`，显式传 `0` 只允许零字节编码。 |
| `http_content_decode_options::max_decoded_bytes_` | `default_max_buffered_body_bytes`（16 MiB） | 累计解码输出的精确上限；超出报告 `decoded_size_exceeded`（显式传 `0` 只允许空表示）。 |
| `max_memory_bytes_`（`http_content_decode_options` / `http_content_encoder_options`） | `SIZE_MAX` | 单个原生 codec 的工作内存上限，只计负载字节；`SIZE_MAX` 表示不另设单 codec 上限。显式设为 `0` 在构造或入口立即抛 `std::invalid_argument`（避免误报 `std::bad_alloc`）。大于 `0` 的显式上限被超出时原生分配失败，以 `std::bad_alloc` 抛出且 codec 进入失败态（Brotli 解码的例外见下文；Brotli 编码在创建原生状态前即按窗口与质量预留峰值工作集）。identity 不使用原生内存，但仍执行 `max_memory_bytes_ == 0` 配置校验。 |
| `memory_`（`http_content_decode_options` / `http_content_encoder_options`） | `nullptr` | 可选的请求共享预算与分配回调（[7.6](#api-http-codec-memory-h)），与 `max_memory_bytes_` 同时生效；`nullptr` 使用 `operator new` / `delete` 且无共享预算。所指对象须活过使用它的 codec。 |
| `http_content_encoder_options::compression_level_` | `std::nullopt` | `std::nullopt` 使用该 coding 的默认级别。显式值须在 gzip/deflate `-1..9`、Brotli `0..11`、zstd `ZSTD_minCLevel()..ZSTD_maxCLevel()` 内；identity 拒绝任何显式级别。违反时编码器构造抛 `std::invalid_argument`。 |

| 函数 | 语义 |
| --- | --- |
| `decode_http_content(coding, input, options = {})` | 解码一个完整表示。未知/非法 `coding` 枚举值返回 `tl::unexpected(http_content_decode_error::unsupported_coding)`（不同于 `http_content_decoder` / `http_content_encoder` 构造时抛 `std::invalid_argument`）；`options.max_memory_bytes_ == 0` 仍抛 `std::invalid_argument`。gzip 多成员与 zstd 多帧一直消费到输入末尾；Brotli 尾随字节被拒绝（`invalid_content`）。精确解码上限 `max_decoded_bytes_` 适用于整个表示；超过上限的 identity 表示在分配前即被拒绝（`decoded_size_exceeded`）。空表示对任何已知 coding 都解码为空内容。 |
| `decode_http_content(codings, input, options = {})` | 校验 `options.max_memory_bytes_ != 0` 后先检查整栈：超过 `max_content_codings`（8）层或含未知枚举值时直接返回 `tl::unexpected(http_content_decode_error::unsupported_coding)`，不分配解码器、不读取正文。按 `Content-Encoding` 应用顺序的逆序逐层解码；空栈按 `identity` 处理。仅原始输入为空时允许省略编码帧；否则任何压缩层未收到编码字节都返回 `invalid_content`。`max_decoded_bytes_` 约束每个中间表示，每个中间表示在下一级完成前释放。 |
| `encode_http_content(coding, input, options = {}, encoder_options = {})` | 等价于新建 `http_content_encoder(coding, encoder_options)` 并调用一次 `encode(input, options)`；构造与编码异常同 `http_content_encoder`。 |

解码器工作内存同样受解码上限约束：`br` 声明的环形缓冲超过该上限可容纳的大小时（约为上限的三倍加 3 MiB 固定表空间）直接返回 `decoded_size_exceeded`，不按对端声明的窗口分配；若显式 `max_memory_bytes_` 比该推导上限更紧，则按上表抛 `std::bad_alloc`。`zstd` 解码器按 RFC 9659 接受最大 8 MiB 窗口（协议要求的下限）。编码侧 Brotli 一律使用 19 位窗口并在构造原生实例前按配置窗口与质量预留峰值工作集（`BrotliEncoderEstimatePeakMemoryUsage`，不低于 4096 字节），预算不足在进入 Brotli 内部前即抛 `std::bad_alloc`；zstd 编码窗口不超过 RFC 9659 的 8 MiB。

#### 7.2.2 `class http_content_encoder`

唯一的内容编码器：整段 `encode()` 与增量 `write()` / `finish()` 运行同一编解码流。不可复制、不可移动。

| 成员 | 语义 |
| --- | --- |
| 构造 | 未知 coding 或 `compression_level_` 违反 [7.2.1](#api-http-content-codec-h) 选项表抛 `std::invalid_argument`；原生状态无法创建抛 `http_content_codec_error`，内存上限或分配失败抛 `std::bad_alloc`（回调异常保留原类型）。 |
| `coding()` | 构造时的 coding。 |
| `write(input, output, flush = false)` | 消费全部 `input` 并把编码字节追加到调用方拥有的 `output`，不保留任一视图。`input` 可以借用 `output`，包括末尾的 NUL；压缩写入在追加可能使其失效前先做快照。`flush == true` 时输出所有待发字节，用于 SSE 等低延迟流。空输入合法（包括重复 flush），不结束流。 |
| `finish(output)` | 结束流并追加剩余字节；幂等。 |
| `encode(input, options)` | 在 `max_encoded_bytes_` 精确输出上限内编码一个完整表示（超出返回 `tl::unexpected(http_content_encode_error::encoded_size_exceeded)`，上限语义见 [7.2.1](#api-http-content-codec-h)）。只接受新流；增量写入已消费输入或已刷新编解码器时，抛 `std::logic_error` 且不改变流，调用方仍可继续 `write()` 或 `finish()`。 |
| `reset()` | 让任意阶段的编码器回到全新活动流。zlib 与 zstd 复用工作内存；Brotli 无原生重置，重建状态可能分配。重置失败（抛异常）使编码器保持 `failed`。 |
| `fresh()` | 是否处于未消费任何输入且未刷新的全新初始态（构造后或成功 `reset()` 后为 `true`，供外部池判断编码器能否直接复用而不必重置，亦表示可安全调用 `encode()`）。 |
| `state()` | `active`：可 `write()`，新流还可 `encode()`；`finished`：成功 `finish()` 或 `encode()`（含返回 `encoded_size_exceeded`）之后；`failed`：编码或重置过程中抛出异常后。只有成功的 `reset()` 回到初始状态。 |

状态规则：`write()` / `finish()` / `encode()` 执行期间若抛出 `std::bad_alloc` 或 `http_content_codec_error`，原生流状态不回滚，编码器立即进入置毒终态 `codec_state::failed`（输入/输出可能已部分推进）；此后在调用 `reset()` 成功恢复到 `codec_state::active` 前，再次调用 `write()` / `finish()` / `encode()` 一律抛 `std::logic_error`（若 `reset()` 自身因分配或原生重置失败抛异常，编码器保持 `codec_state::failed`）。`finished` 时 `write()` / `encode()` 抛 `std::logic_error` 且不改变 `output`，`finish()` 为无操作。`coding()`、`fresh()` 与 `state()` 在任何状态可用。`output` 可以在调用之间清空，并在编码器销毁后仍有效。分配异常在编解码器经其 C API 返回时保留原类型；Brotli 编码器在创建时预留峰值工作集，避免在压缩中途因预算耗尽触发不可恢复的内部 OOM。

#### 7.2.3 `class http_content_decoder`

| 符号 | 契约 |
| --- | --- |
| `http_content_decode_failure` | `decode_failure<http_content_decode_error>`，`error()` 见 [7.1.1](#api-http-content-coding-h)。 |
| `http_content_decode_result` | 单步结果：`decode_need_input`、`decode_output`、`decode_complete` 或 `http_content_decode_failure`（[4.8](#api-decode-step-h)）。 |
| 构造 | identity、gzip、deflate、Brotli、zstd 的唯一流式主链；整段解码与传输解码复用，不缓存完整输入。`coding` 不是已知枚举值抛 `std::invalid_argument`；原生状态无法创建抛 `http_content_codec_error`；内存上限或分配失败抛 `std::bad_alloc`。选项见 [7.2.1](#api-http-content-codec-h)，`options.memory_` 须活过解码器。不可复制或移动。 |
| `decode(input, output)` | 不保留 `input`。identity 输出直接借用 `input`（每步至多 `output.size()` 字节），压缩输出借用 `output`。`output` 为空，或压缩 coding 的非空 `input` 与 `output` 重叠，抛 `std::invalid_argument`。累计输出超过 `max_decoded_bytes_` 返回 `decoded_size_exceeded`；deflate、Brotli 流结束后同一输入仍有字节返回 `invalid_content`，gzip、zstd 继续下一成员 / 帧。原生库在同一步既产出有效字节又报告数据错误时，本步先交付这些字节（`state()` 已为 `failed`），下一次 `decode()` / `finish_input()` 返回类型化失败。 |
| `finish_input() noexcept` | 显式 EOF：identity、已到达编码结束边界或从未收到编码字节（空表示）时完成；否则即截断，返回 `invalid_content`。gzip 多成员与 zstd 多帧只在 EOF 确认最终边界。 |
| `state()` | `active` / `finished` / `failed`。终态下 `decode()` / `finish_input()` 消费 0 字节并重放终态结果。`decode()` 抛出任何异常（含 `std::bad_alloc`、`http_content_codec_error` 及参数 `std::invalid_argument`）均不回滚原生流，立即把解码器置为 `codec_state::failed` 并保留原异常类型；在调用 `reset()` 成功恢复到 `codec_state::active` 前，后续调用重放失败结果。 |
| `reset()` | 以构造时的 coding 与选项开始新表示：zlib、zstd 复用原生状态，Brotli 重建（可能分配）。无法重启抛 `http_content_codec_error` 或 `std::bad_alloc`，解码器保持 `codec_state::failed`。 |

- **输入借用**：`decode()` 在编译期通过 `= delete` 重载拒绝所有元素为 `char` 的右值临时拥有型连续容器（`std::string`、`std::vector<char>`、`std::array<char, N>`）以及 `std::initializer_list<char>`（因 `identity` 模式下返回的 `decode_output` 直接借用 `input`）。传入左值字符串或显式视图时，调用方须保证 identity 输出仍在使用期间输入存储有效。
- **排空顺序**：输出须在复用 `output` 前消费；交付更多输入或 EOF 前，先以 `decode({}, output)` 排空剩余输出。按 `consumed_bytes()` 丢弃输入前缀。

#### 7.2.4 多层内容解码：`decode_content_layers` 与 `class http_content_coding_stack_decoder`

两个入口均要求 `1..max_content_codings` 层，每层须是支持的非 `identity` 编码，且 `max_memory_bytes_` 必须大于零。`decode_content_layers` 还要求 `sink.append_` 非空。违反这些前置条件或向 `window::retain` 传入大于 `limit` 的块时抛 `std::invalid_argument`。

| 符号 | 契约 |
| --- | --- |
| `http_content_decode_edge_bytes` | `4096`：`decode_content_layers()` 中相邻两层活动 coding 之间的固定中间窗口字节数。 |
| `http_decoded_content_sink` | 接收 `decode_content_layers()` 解码切片的同步回调：`context_` 仅在单次调用期间借用，`append_(context, chunk)` 必须在返回前消费完借用的 `chunk`；回调异常原样传播。 |
| `decode_content_layers(codings, input, options, sink)` | 将已校验、非空且不含 `identity` 的编码栈（按 `Content-Encoding` 应用顺序传入，内部按逆序逐层解包）解码进 `sink`。成功返回 `std::nullopt`，数据/上限错误返回对应 `http_content_decode_error`；原生故障抛 `http_content_codec_error`，分配失败抛 `std::bad_alloc`。 |
| `http_content_coding_stack_decoder` | 分帧多层 `Content-Encoding` 流式解码器（不可复制、无 `reset()`）。调用方须传入已校验、非空且不含 `identity` 的 `codings` 与满足 `reservation.resize_to(std::size_t)` 的预算预留对象 `reservation`（`reservation` 与 `options.memory_` 均须活至解码器销毁）；中间窗口扩容在解码线程同步通过 `resize_to` 计费。`options.memory_` 非空时在构造期即建立原生解码链以先计入原生内存，否则延迟到首次 `decode()`。 |
| `chunk_bytes` | `16 * 1024`（16 KiB）：单次流式解包推荐块尺寸。 |
| `max_ratio` / `ratio_exceeded()` | 可选解压膨胀比上限（`0` 关闭；非零时在累计解码超过 1 MiB 宽限后检查 `decoded > max(1, wire_bytes) * max_ratio`）。触发后以 `decoded_size_exceeded` 失败且 `ratio_exceeded()` 返回 `true`。 |
| `has_pending_work()` | 上一次 `decode()` 后级联解码器中是否仍有待排空的中间/输出数据；调用方应在喂入下一段线面分片前继续排空。 |
| `decode(wire, scratch, output_limit)` | 最终输出借用 `scratch`，单步不超过 `output_limit`。要求 `1 <= output_limit <= scratch.size()`，且 `wire` 不得与解码所用的写入区重叠（多层解码可能使用整个 `scratch`），否则抛 `std::invalid_argument`。失败或异常后丢弃解码器（无 `reset()`）。 |
| `finish_input() noexcept` | 提交输入 EOF，校验各层编码边界；截断或非法时返回 `http_content_decode_error`，干净结束返回 `std::nullopt`。即使此前没有输入，EOF 也生效；之后再提交非空输入返回 `invalid_content`，不消费字节。 |
| `http_content_coding_stack_decoder::window` | 层间或跨读保留单个解码块的按需增长窗口：`prepare(scratch)` 在已分配容量足够时返回自有存储切片，否则借用 `scratch`；`retain(chunk, limit, stream)` 在需要跨调用保留时按 2 的幂（上限 `limit`）调整容量并同步经 `stream` 的 `reservation` 计费，返回视图有效至下一次 `prepare()` 或窗口析构。 |

### 7.3 [`"ruvia/http_transfer_coding.h"`](../ruvia-http/include/ruvia/http_transfer_coding.h)
<a id="api-http-transfer-coding-h"></a>

`Transfer-Encoding` 语法解析、跨字段行接收方列表累积状态机，以及压缩传输编码（`gzip`、`deflate`）的唯一增量解码入口（结果采用 [`decode_step`](#api-decode-step-h) 三态契约）。`http_codec_memory` 仅前置声明，传入非空预算时须包含 [`"ruvia/http_codec_memory.h"`](#api-http-codec-memory-h)。HTTP/1 正文解码器如何组合它见 [`"ruvia/http1_message_body.h"`](#api-http1-message-body-h)。

#### 7.3.1 `Transfer-Encoding` 语法解析与累积状态

| 符号 | 语义 |
| --- | --- |
| `is_valid_http_transfer_parameter(part)` | 校验单个已修剪 OWS 的 RFC 9112 §7 `transfer-parameter`（`token BWS "=" BWS ( token / quoted-string )`）。 |
| `http_parse_transfer_coding_syntax(item, coding, has_parameters)` | 解析单个 `Transfer-Encoding` 列表项：校验首段 coding token 及其后全部 `;` 参数语法。成功返回 `true`，此时 `coding` 借用 `item` 且 `has_parameters` 指示是否携带参数；失败返回 `false`（出参未指定）。`item` 为 `borrowed_text`，拒绝临时拥有型字符串。 |
| `http_transfer_encoding_parse_status` | `ok`（0，语法合法且全部为受支持的传输编码）、`malformed`（1，语法畸形、出现带参数的已知编码或重复 `chunked`）、`unsupported`（2，语法合法但含未知/非传输编码、`chunked` 不在末位或压缩层数超过 `max_content_codings`）。 |
| `http_non_chunked_transfer_encoding` / `http_final_chunked_transfer_encoding` | 已解析 `Transfer-Encoding` 列表的两种封闭形态（无公开构造，仅由 `http_transfer_encoding_state` 产生）：分别表示尚未以 `chunked` 结尾的压缩栈，与以单个最终 `chunked` 结尾的压缩栈；`transfer_codings() const&` 借用对象内联栈，右值重载删除。 |
| `http_transfer_encoding_value` | 持有上述二选一形态的值对象（可拷贝/无异常移动构造，禁止拷贝/移动赋值）；`non_chunked() const&` 与 `final_chunked() const&` 返回指向当前分支的指针或 `nullptr`，右值重载删除。 |
| `http_transfer_encoding_state` | 按顺序累积 `Transfer-Encoding`，每次 `parse_field(field_value)` 需传入完整的列表成员，忽略空成员（RFC 9110 §5.6.1.2）。即使已遇 `unsupported` 也会捕获后续 `malformed`；返回 `malformed` 时不提交本次变更，返回 `ok` 或 `unsupported` 时更新 `value()` 与 `unsupported()`。`value() const&` 尚未调用成功前为 `std::nullopt`，右值重载删除。 |

HTTP/1 请求和响应头解析器按顺序合并同名 `Transfer-Encoding` 字段。若带引号的编码参数跨越字段行，行间的逗号属于参数值，不会引入新的编码。未闭合的引号仍报告 `invalid_transfer_encoding`；语法和分帧合法但编码不受支持时报告 `unsupported_transfer_encoding`（[RFC 9110 §§5.2、10.1.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.2)、[RFC 9112 §6.1](https://www.rfc-editor.org/rfc/rfc9112.html#section-6.1)）。

#### 7.3.2 `class http_transfer_coding_stack_decoder`

一次 `decode()` / `finish_input()` 的结果是以下之一：`decode_need_input`（需要更多输入）、`decode_output`（解码字节位于调用方 `output` 存储中）、`decode_complete`（所有编码层结束）、`http_transfer_coding_decode_failure`（数据错误，`error()` 为 [`http_content_decode_error`](#api-http-content-coding-h)）。`consumed_bytes()` 给出本步消费的输入字节数。

| 成员 | 语义 |
| --- | --- |
| 构造 | `codings` 为同步消费的 [`argument_list<http_content_coding>`](#api-borrowed-text-h)（接受 `{...}` 花括号列表、临时容器与 `span`），构造期复制协议顺序列表并逆序解码。`codings` 为空或多于 `max_content_codings`（8），或任一 coding 不满足 `is_http_transfer_coding()`（只允许 `gzip`、`deflate`），抛 `std::invalid_argument`。`decoded_limit` 由每一层独立执行（取 `read_ceiling()`）。`memory` 为所有层共享的 [`http_codec_memory`](#api-http-codec-memory-h) 请求预算，不另设单 codec 上限；`nullptr` 使用标准分配器且无共享预算；非空时须活过解码器。编解码器无法创建抛 `http_content_codec_error`，预算不足或分配失败抛 `std::bad_alloc`。 |
| `decode(input, output)` | 消费输入并把解码字节写入 `output`；解码器处于 `active` 时，`output` 为空或与 `input` 重叠会抛 `std::invalid_argument`，不消费输入也不改变状态。输出视图借用调用方暂存区，复用前须消费；请求更多输入前须先用 `decode({}, scratch)` 排空输出。不保留 `input`。 |
| `finish_input() noexcept` | 提交分帧 EOF；层间仍有待解码字节时返回 `decode_need_input`。线上从未收到字节时各层按空内容完成；线上已收到字节而某内层未收到任何字节时返回 `invalid_content`；未到结束边界的截断层同样返回 `invalid_content`。 |
| `state()` | `active` / `finished` / `failed`。 |
| `reset()` | 用构造时的 codings 与上限开始新的编码体，保留编解码器存储；编解码器无法重启时抛 `http_content_codec_error`，解码器随后不可用。 |

数据错误以类型化失败值返回，并保留精确的线上消费量。编解码器异常（包括分配失败）原样抛出，解码器立即进入 `failed`，后续调用返回 `invalid_content`。已完成或已失败的解码器重复其终态结果且不消费输入（编码结束后多余字节的含义由调用方裁决），只有 `reset()` 开始另一个编码体。解码器须保持在稳定地址直至销毁（不可移动）。

传输压缩编码只支持 `gzip`（含 `x-gzip`）与 `deflate`。`compress`（含 `x-compress`）不带参数时与 `br`、`zstd`、`identity` 及未知 coding 一样报告为不支持（请求对应 `501`）；`compress`、`gzip`、`deflate` 及其别名带参数时按 RFC 9112 §7.2 报告 `invalid_transfer_encoding`（请求对应 `400`），见 [`"ruvia/http1_message_body.h"`](#api-http1-message-body-h)。

### 7.4 [`"ruvia/http_multipart.h"`](../ruvia-http/include/ruvia/http_multipart.h)
<a id="api-http-multipart-h"></a>

`multipart/form-data`（RFC 7578，边界语法 RFC 2046）的边界提取、一次性缓冲解析与流式增量解析。畸形或超限的对端字节以值报告。Web 的请求体入口为 `c.read_multipart()` 与 `c.multipart_stream()`，见 [Web 手册](ruvia-web.md#api-context-h)。

#### 7.4.1 `class multipart_boundary` 与边界提取

`multipart_boundary` 以内联存储（最多 70 字节）保存校验过的 RFC 2046 边界值，不分配，所有解析器消费同一值，不会引用悬垂的 `Content-Type` 子串。合法值：1–70 字节，由 `0-9A-Za-z'()+_,-./:=?` 与空格组成，且不以空格结尾。显式构造遇非法值抛 `std::invalid_argument`；`try_parse` 返回 `std::nullopt` 而不抛。`value() const&` 借用本对象，右值重载删除。

`parse_multipart_boundary(content_type)` 按 [HTTP `Content-Type` 参数语法](#api-http-content-negotiation-h)提取 `multipart/form-data` 的边界：忽略空参数槽，要求 `boundary` 唯一且非空，解码 quoted-pair 后由 `multipart_boundary` 持有。外层参数的 token 不允许 `{`、`}`（可放入引号内）；part 内的字段遵循 MIME 语法。

| `multipart_boundary_error` | 含义 |
| --- | --- |
| `not_form_data`（0） | 媒体类型不是 `multipart/form-data`。 |
| `invalid_boundary`（1） | 声明是 `multipart/form-data`，但 `boundary` 缺失、重复、为空或语法非法。 |

`make_http_protocol_error(multipart_boundary_error)` 把错误映射为 [`http_protocol_error`](#api-http-protocol-h)（含应答状态）。

#### 7.4.2 解析选项、part 与错误

`multipart_parse_options`：`boundary_` 无默认值（必须提供）；`max_parts_` 默认 `1024`；`max_metadata_bytes_` 默认 `1024 * 1024`（1 MiB），按累计线上 part 首部字节限制解码后的名称、文件名与元数据。`max_parts_ == 0` 或 `max_metadata_bytes_ == 0` 在 `multipart_parser` 构造与 `parse_multipart_body` 入口均抛 `std::invalid_argument`。

接收 `Content-Disposition` 时，`name` 和 `filename` 支持按编号拼接 MIME 分段参数，如 `filename*0*=utf-8''caf%C3%A9; filename*1=.txt`。首段编码前缀中的字符集和语言均可留空。字符集名允许带点的别名，不接受 `*`、`|`、`{`、`}`（[RFC 2231 §7](https://www.rfc-editor.org/rfc/rfc2231.html#section-7)、[勘误 357](https://www.rfc-editor.org/errata/eid357)、[勘误 5433](https://www.rfc-editor.org/errata/eid5433)）。非空语言须为语言标签，不能用 `*` 或 `en_US`。仅解码带编码标记的段，不做字符集转换；缺段、重号或普通值与分段值并存均拒绝。独立的 `filename*` 仍忽略（[RFC 7578 §5.1.3](https://www.rfc-editor.org/rfc/rfc7578.html#section-5.1.3)）。

`multipart_part`（一次性解析结果，不能由用户构造）：`name()` 为 `Content-Disposition` 的 `name`，`filename()` 为 `filename`（`has_filename()` 区分“无 filename 参数”与空 filename），`content_type()` 为 part 的媒体类型（未给出时为空；`Content-Transfer-Encoding` 为未知编码时按 RFC 2045 §6.4 返回 `application/octet-stream`），`body()` / `body_bytes()` 为 part 正文的文本或二进制视图。借用规则：未改写的名称、文件名、`Content-Type` 与正文借用调用方拥有的请求体；折叠续行的首部块与转义名称由对象自身拥有字符串存储。`name` / `filename` / `content_type` 的右值重载删除（可能指向对象内部存储）；右值可通过 `take_name() &&` / `take_filename() &&` / `take_content_type() &&` 提取为 `std::string`：内部已拥有独立字符串存储时零拷贝移出，当前仍借用请求体切片时需分配 `std::string` 复制（非 `noexcept`，抛 `std::bad_alloc` 时具强异常安全保证，原对象不变）；提取成功后仅被提取的对应元数据视图变空（`take_filename() &&` 同时将 `has_filename()` 置为 `false`），`body()` / `body_bytes()` 与其余未提取字段保持有效。`body()` / `body_bytes()` 始终借用原始输入，因此无右值限制。复制赋值先准备全部元数据再提交，失败时两端保持原值；移动不分配。

`multipart_stream_part`（流式 `poll()` 产出，不能由用户构造）：同名访问器语义同上，但所有视图仅在下一次 `feed()`、`finish_input()`、`poll()` 或 `reset()` 之前有效。`phase()`：

| `multipart_chunk_phase` | 含义 |
| --- | --- |
| `complete`（0） | 本块即整个 part 正文。 |
| `first`（1） | 跨多块的 part 的第一块。 |
| `middle`（2） | 中间块。 |
| `last`（3） | 最后一块（part 结束）。 |

- **Part 首部语法**：接收时允许字段名与冒号之间的 SP / HTAB，不允许字段名内部空白；此规则不适用于 HTTP 消息头（RFC 5322 §§4、4.5.8）。`Content-Type` 和 `Content-Disposition` 接受词法单元之间的 MIME 注释（RFC 2183 §2）；引号内的括号和分号仍是参数内容。
- **传输编码**：一次性和流式解析都保留正文原始字节，不做 MIME 解码。未知编码按 `application/octet-stream` 交付。显式指定已知编码时，`multipart/*`、`message/rfc822`、`message/http`、`message/sip` 和 `message/sipfrag` 仅接受 `7bit`、`8bit`、`binary`，`message/bhttp` 仅接受 `8bit`、`binary`（RFC 2045 §6.4、RFC 6532 §3.5、RFC 2046 §§5.1–5.2、RFC 9112 §10.1、RFC 9292 §7）。
- **其他 `message/*` 子类型**：`partial`、`external-body`、`delivery-status`、`tracking-status`、`feedback-report` 和 `disposition-notification` 仅允许 `7bit`；`global-delivery-status` 和 `global-disposition-notification` 允许 `8bit`、`base64`、`quoted-printable`。这些限制不适用于 `message/global`（RFC 3464 §2.1、RFC 3886 §3.1、RFC 5965 §7.1、RFC 8098 §3.1、RFC 6533 §§6.4–6.5、RFC 6532 §3.5）。
- **前言**：首个合法分隔符之前的行按 MIME 前言忽略（RFC 2046 §5.1.1），包括仅与边界同前缀的行。

| `multipart_parse_error` | 含义 |
| --- | --- |
| `incomplete_body`（0） | 已调用 `finish_input()`（或一次性解析到达输入末尾）时仍处于等待分隔符、part 首部或 part 正文的状态，即收尾分隔符之前输入结束。 |
| `invalid_delimiter` | 首个分隔符就是收尾符（没有任何 part）、part 首部行以边界前缀开头，或正文中的边界前缀后没有合法的 part 分隔符或收尾分隔符。单个空值 part 合法。 |
| `preamble_too_large` | 前导内容超过 64 KiB，不计属于首个分隔符的 CRLF（RFC 2046 §5.1.1）。 |
| `part_headers_too_large` | 单个 part 首部块（含结尾 CRLF CRLF）超过 64 KiB。 |
| `invalid_part_headers` | 首部行缺少 `:`、字段名或字段值非法，`Content-Type` 重复或不是合法媒体类型，或 `Content-Transfer-Encoding` 重复、不是单个编码 token 或与媒体类型不兼容。嵌套 `multipart/*` 须声明合法的 `boundary`，解码后不得与外层边界相同或以它为前缀。`message/partial` 须含 `id` 和 `number`；分片编号从 1 开始，不能超过给出的 `total`。单个 part 不足以判定是否为必须携带 `total` 的末片。`message/external-body` 须含 `access-type`（[RFC 2046 §§5.1.1、5.2.2、5.2.3.1](https://www.rfc-editor.org/rfc/rfc2046.html#section-5.2)）。这些参数可按 [RFC 2231 §§3–4](https://www.rfc-editor.org/rfc/rfc2231.html#section-3) 分段和百分号编码，段号从 0 开始、连续且不重复。忽略的扩展参数允许空的编码续段，如 `note*1*=`，但首段不可省略字符集和语言分隔符。未知传输编码按 `application/octet-stream` 处理，不解释这些参数（[RFC 2045 §6.4](https://www.rfc-editor.org/rfc/rfc2045.html#section-6.4)）。 |
| `invalid_content_disposition` | `Content-Disposition` 缺失、重复、不是 `form-data`，或其参数语法非法/参数名重复。空首部块在首个空行即报缺失，不继续把正文当作首部读取（RFC 7578 §4.2）。 |
| `missing_field_name` | `Content-Disposition` 合法但缺少 `name` 参数。 |
| `delimiter_line_too_large` | 分隔符行（含尾随填充）超过 64 KiB。 |
| `too_many_parts` | 开始解析新 part 时已达到 `max_parts_`。 |
| `metadata_too_large` | 累计 part 首部块字节（含结尾 CRLF CRLF）超过 `max_metadata_bytes_`。 |

`make_http_protocol_error(multipart_parse_error)` 把错误映射为 [`http_protocol_error`](#api-http-protocol-h)。`multipart_poll_result` 为 [`decode_step`](#api-decode-step-h)：需要输入、一个借用 part 块、正文结束或失败；解析器自持缓冲输入，`consumed_bytes()` 恒为零。`multipart_body_parse_result` 为全部 part 或首个失败（与 `poll()` 报告的相同）。

#### 7.4.3 `class multipart_parser` 与一次性解析

分段的 `Content-Type` 和 `Content-Disposition` 即使包含未使用的扩展参数，也按属性名忽略大小写、分别检查续段。编号可乱序到达，但必须从 0 开始连续且不重复；`x*0` 与 `X*0*` 属于同一编号（[RFC 2231 §3](https://www.rfc-editor.org/rfc/rfc2231.html#section-3)）。未知传输编码的分段按 `application/octet-stream` 交付，仍检查原 `Content-Type` 的字段语法和续段编号，但不按原媒体类型解释参数值（[RFC 2045 §6.4](https://www.rfc-editor.org/rfc/rfc2045.html#section-6.4)）。

分段的 `Content-Type: text/calendar` 可重复指定 `component` 和 `optinfo` 参数，但不能重复整个 `Content-Type` 字段。`method`、`component`、`optinfo` 在 MIME 续段重组和解码后逐项校验，值必须非空且仅含 ASCII 字母、数字或 `-`（[RFC 5545 §8.1](https://www.rfc-editor.org/rfc/rfc5545.html#section-8.1)）。

| 成员 | 语义 |
| --- | --- |
| `feed(chunk)` | 把输入复制进解析器自有缓冲（复用 [`http_io_buffer`](#api-http-io-buffer-h)，增长时只复制未消费字节），`chunk` 可借用最近一次 part 正文；分配失败时该正文视图仍有效，可原样重试。解析器不处于活动状态或输入已结束时抛 `std::logic_error`。 |
| `finish_input() noexcept` | 标记外层 HTTP 正文结束，使恰好在 EOF 结束的收尾分隔符与跨块拆分的行可被区分。 |
| `poll()` | 仅接受左值解析器，返回的 part 块借用解析器。失败是终态：之后的 `poll()` 重复同一错误。若拥有 part 元数据时抛出分配异常，该 part 保持待定且不消耗限额，资源恢复后可重试 `poll()`。 |
| `state()` | `active` / `finished` / `failed`。 |
| `reset() noexcept` | 以构造时的边界与限额开始新正文。 |

- **缓冲回收**：part 元数据复制完成后即释放超过 4 KiB 的首部展开缓冲。`poll()` 返回正文结束或失败时，以及 `reset()` 时，释放其他超过 4 KiB 的暂存缓冲。最后一个 part 的视图在返回时仍有效。

`parse_multipart_body(body, options)` 提供 `std::string_view` 与 `byte_view` 两个无 I/O 一次性解析重载，结果中 part 正文借用 `body`；来自折叠首部块或转义参数的名称、文件名与 `Content-Type` 拥有独立存储，未改写的首部切片继续借用 `body`。对应的两个 `= delete` 模板重载分别在编译期拒绝元素为 `char`（如临时 `std::string`）和元素为 `std::byte`（如临时 `std::vector<std::byte>`）的右值临时拥有型连续容器，防止返回结果中的借用视图悬垂。

```cpp
const auto boundary = ruvia::parse_multipart_boundary(content_type);
if (boundary) {
    auto result = ruvia::parse_multipart_body(body, {.boundary_ = *boundary});
    if (result) {
        for (const auto& part : *result) { /* part.name(), part.filename(), part.body() 借用 body */ }
    }
}
```

### 7.5 [`"ruvia/http_server_sent_events.h"`](../ruvia-http/include/ruvia/http_server_sent_events.h)
<a id="api-http-server-sent-events-h"></a>

Server-Sent Events（WHATWG HTML “Server-sent events”）的服务端消息格式化与客户端 `text/event-stream` 增量解析。依赖 [`"ruvia/decode_step.h"`](#api-decode-step-h)、[`"ruvia/http_protocol.h"`](#api-http-protocol-h)（`protocol_byte_limit`、`default_max_sse_event_bytes`）、[`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)。Web 层 `sse_writer` 见 [ruvia-web](ruvia-web.md)。

#### 7.5.1 `struct sse_message` 与格式化

`format_sse_comment(borrowed_text comment)` 生成完整的 UTF-8 注释块；`append_sse_comment(std::string& output, borrowed_text comment)` 将其追加到已有缓冲。CR、LF 和 CRLF 各自分隔注释行，末尾空行结束整个块。注释适合保活，不派发数据事件。非法 UTF-8 抛 `std::invalid_argument`。追加允许输入引用 `output`，失败保留已有字节。

`sse_message` 可在格式化前保存，字段以 [`borrowed_text`](#api-borrowed-text-h) 零拷贝借用文本，同时拒绝临时拥有型字符串，避免保存的消息带着已经悬垂的视图。字段默认均为空/缺失。`data_` 缺失时不输出 `data` 字段（只有 event/id/retry 的块不会派发 MessageEvent）；`data_` 存在但为空时输出 `data:`，派发一个数据为空的事件。

`format_sse_message(message)` 生成并返回拥有型完整 UTF-8 事件块；`append_sse_message(output, message)` 按同一语法将格式化字节追加到可复用的 `output` 末尾（允许 `message` 中的视图别名 `output`，校验失败或抛 `std::bad_alloc` / `std::length_error` 时完整保留 `output` 原有字节不变）。两者均按固定顺序输出：非空 `event_` 为 `event: <type>`；`id_` 存在时为 `id: <id>`（空 id 输出 `id:`）；`retry_` 存在时为 `retry: <毫秒>`；`data_` 存在时按 CR/LF 换行拆分为多行 `data: <line>`；最后一个空行结束。以下情形抛 `std::invalid_argument`：`event_` 或 `id_` 含 CR/LF、`id_` 含 NUL、`retry_` 为负、任一文本字段不是合法 UTF-8。结果超出字符串容量抛 `std::length_error`。

- **单遍扫描**：`event` 和 `id` 在校验 UTF-8 时同时检查禁用字符；`data` 在校验 UTF-8 时拆分 CR、LF、CRLF，末尾换行保留为空 `data` 行。

示例（Web 层写入同一结构，见 [`examples/http_server.cpp`](../examples/http_server.cpp)）：

```cpp
const std::string frame = ruvia::format_sse_message(
    {.data_ = "heartbeat", .event_ = "tick", .id_ = "2", .retry_ = std::chrono::milliseconds{3000}});
// "event: tick\nid: 2\nretry: 3000\ndata: heartbeat\n\n"
```

#### 7.5.2 `class sse_parser`

`sse_parser_options::event_limit_` 默认 `protocol_byte_limit::limited(default_max_sse_event_bytes)`（16 MiB，见 [`"ruvia/http_protocol.h"`](#api-http-protocol-h)）。预算涵盖数据行及其 LF、当前事件类型和待提交的 `id` 字段值，包括 UTF-8 替换产生的字节。重复的 `event` 覆盖前值，不累计占用配额；空值恢复默认类型 `message`。注释与被忽略字段不占配额。

| `sse_parse_error` | 含义 |
| --- | --- |
| `event_limit_exceeded`（0） | 一个事件超过 `event_limit_`；解析器进入 `failed`。 |

`sse_event`（WHATWG HTML “Dispatch the event” 派发的一个事件，只能由解析器产生）：`type()` 为事件类型，未命名时为 `"message"`；`data()` 为以 LF 连接的数据行，不带末尾 LF；`last_event_id()` 为派发时的最后事件 ID。视图借用解析器，有效至解析器下一次 `parse()`、`finish_input()`、`reset()`、移动或销毁；所有视图都是合法 UTF-8。

`sse_parser` 是一个响应正文的 sans-I/O `text/event-stream` 解析器（WHATWG HTML “Parsing an event stream”），接受任意大小的分块：

- 跳过一个前导 UTF-8 BOM；行结束于 CRLF、LF 或 CR（包括跨块拆分的 CRLF）。
- 事件值中的非法 UTF-8 按最大子序列替换为 U+FFFD。
- 处理 `event`、`data`、`id`、`retry` 字段；注释与其他字段被忽略。`id` 遇到 NUL 时即丢弃已缓冲的值并跳过行内剩余字节，NUL 前的字节仍受配额限制；`retry` 仅接受非空 ASCII 数字（超出范围饱和）。
- 每个输入字节只扫描一次：未完成行只保留其字段路由后的值，从不缓存原始行。流结束时丢弃未完成的行或事件。
- **缓冲回收**：处理完字段后，已丢弃或被替换的字段值仅保留不超过 4 KiB 的暂存容量。
- **异常**：解析中若分配失败，丢弃未完成的事件并进入 `failed`，保留已提交的 `Last-Event-ID`，原样抛出异常。

| 成员 | 语义 |
| --- | --- |
| `parse(input) &` | 消费输入直到下一个事件完整、流失败或输入耗尽。结果为 `decode_need_input`、`sse_event` 或 `sse_parse_failure`。`consumed_bytes()` 计到完成事件的空行（同块 CRLF 计两字节）；超限时计到首次超限的字节，不受分块位置影响；需要更多输入时为全部输入。调用方以未消费后缀续读。非 `active` 状态调用抛 `std::logic_error`；右值重载删除。 |
| `finish_input() noexcept` | 流结束：`active` 解析器丢弃未完成事件并进入 `finished`；其他状态无效果。 |
| `reset() noexcept` | 唯一离开 `finished` / `failed` 的方式：开始新流，保留不超过 4 KiB 的缓冲容量。 |
| `state()` | `active` / `finished` / `failed`。 |
| `last_event_id() const&` | 空行提交最新合法 `id`（包括空值），转移存储而不复制。流结束或失败时丢弃未提交的 `id`，保留已提交的 `Last-Event-ID`。视图借用解析器，右值重载删除。 |
| `reconnection_time()` | 最近一个合法 `retry` 字段；未收到前为 `std::nullopt`。 |
| 移动构造 | 接管解析进度与重连元数据；已返回事件的视图失效。源对象自动 `reset()` 回到干净的 `active` 初始态（不保留重连元数据），可直接复用或析构。 |

```cpp
ruvia::sse_parser parser;
std::string_view rest = chunk;
for (;;) {
    auto step = parser.parse(rest);
    rest.remove_prefix(step.consumed_bytes());
    if (const auto* event = step.get_if<ruvia::sse_event>()) {
        handle(event->type(), event->data());       // 在下一次 parse() 前消费
        continue;
    }
    if (step.holds<ruvia::sse_parse_failure>()) { /* event_limit_exceeded */ }
    break;                                           // decode_need_input：等待下一块
}
```

### 7.6 [`"ruvia/http_codec_memory.h"`](../ruvia-http/include/ruvia/http_codec_memory.h)
<a id="api-http-codec-memory-h"></a>

原生 C 库编解码器与协议引擎（内容编码器、内容解码器、传输编码栈解码器、`http2_connection`、`http3_connection` 以及 `ruvia-web` 的 QUIC 连接）共享的工作内存预算与可选分配回调。只依赖标准库。使用方见 [7.2](#api-http-content-codec-h) 选项表的 `memory_`、[7.3](#api-http-transfer-coding-h) 构造参数 `memory`、[11.4](#api-http2-connection-h) 与 [12.1](#api-http3-connection-h)。

| 公开入口 | 契约 |
| --- | --- |
| `http_codec_allocation_callbacks` | `context_` 原样传给两个回调。`allocate_` 返回至少 `bytes` 字节、按 `alignment` 对齐的块，可抛任意异常，返回 `nullptr` 视为 `std::bad_alloc`；`deallocate_` 收到与分配时相同的 `pointer` / `bytes` / `alignment`，不得抛异常。回调收到的 `bytes` 含库内部记录块大小的前缀，因而大于计入预算的负载字节。 |
| `http_codec_memory(max_bytes, callbacks)` | 原生编解码与协议引擎工作内存预算，默认无上限、使用 `operator new` / `delete`。`allocate_` 与 `deallocate_` 必须同时为空或同时非空，否则抛 `std::invalid_argument`。注意：**`max_bytes == 0` 在构造时合法、不抛 `std::invalid_argument`**（与 `http_content_*_options::max_memory_bytes_ == 0` 及 H2/H3/QUIC `memory_.max_bytes_ == 0` 在构造/入口抛 `std::invalid_argument` 不同），而是在后续任何非零字节预留时直接抛 `std::bad_alloc` 且不调用底层 `allocate_`。不引入池、Arena 或 pmr 层。不可复制或移动。 |
| `http_codec_memory_options` | 单连接 `max_bytes_` 上限与可选的外部 `budget_` 同时生效。`budget_` 借用至连接销毁；`max_bytes_ == 0` 时创建连接抛 `std::invalid_argument`。QUIC 和内嵌的 HTTP/3 共用一份计数，不各自获得一份上限。 |
| `live_bytes()` / `max_bytes()` | 当前活跃原生负载字节（含活动峰值工作集预留，不含分配器元数据）与构造时上限；全部绑定的 codec 与连接释放后 `live_bytes()` 归零。 |

- **寿命与并发**：非线程安全；其地址及回调上下文必须活到所有绑定的 encoder、decoder、transfer decoder 及 HTTP/2 / HTTP/3 / QUIC 连接销毁。
- **预算与存储解耦**：内部适配层（经私有 `reserve_bytes` / `release_bytes` 与 `allocate_storage` / `deallocate_storage`）将负载预算记账与底层块分配分离：支持在创建前预留整段峰值工作集（如 Brotli 编码器），支持重分配时仅按净增量预留并在缩容后退还差额；单次预留超过 `max_bytes() - live_bytes()` 时不调用存储回调、直接产生 `std::bad_alloc`，存储分配失败时退还本次预留，使共享预算的另一实例在回调期间也不能透支。回调异常在 C 边界捕获，返回 C++ 后保留原类型重抛。异常后各实例的状态见 [7.2](#api-http-content-codec-h)、[7.3](#api-http-transfer-coding-h)、[11.4](#api-http2-connection-h)、[12.1](#api-http3-connection-h)。

## 8. 目标、源站、转发与连接元数据

### 8.1 [`"ruvia/http_authority.h"`](../ruvia-http/include/ruvia/http_authority.h)
<a id="api-http-authority-h"></a>

RFC 3986 / RFC 9110 authority 与 HTTP 源站（origin）的借用型值：解析 `Host` / `:authority`、按 scheme 默认端口比较 authority、构造源站并序列化其 authority。端口输入使用 [`"ruvia/ip_address.h"`](#api-ip-address-h) 的 `port_number`，scheme 使用 [`"ruvia/http_message.h"`](#api-http-message-h) 的 `http_scheme`，借用输入使用 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h) 的 `borrowed_text`。

#### 8.1.1 IP 字面量与 authority 解析

| 符号 | 语义 |
| --- | --- |
| `is_valid_http_ipv4_literal` / `is_valid_http_ipv6_literal` | 校验数值 IP 主机语法（RFC 3986 `IPv4address` / `IPv6address`），输入不带 URI 方括号。 |
| `http_authority_port_kind::absent` | authority 中没有 `:port` 部分。 |
| `http_authority_port_kind::empty` | 出现 `:` 但端口为空（如 `example.com:`）；语法上与 `absent` 区分，比较 HTTP 源站时两者都映射为 scheme 默认端口。 |
| `http_authority_port_kind::value` | 显式数值端口（含 `:0`）。 |
| `http_authority_view` | 已校验、借用型的 RFC 3986 authority（不含 userinfo）。只能由 `parse_http_authority` 获得；视图借用传入文本，文本须在使用期间存活且不变。 |
| `host()` | 主机文本；IP-literal 保留方括号（如 `[::1]`）。 |
| `host_kind()` / `port_text()` | 已解析的主机类别与原始端口数字切片（保留前导零）；空端口与缺省端口通过 `port_kind()` 区分。 |
| `port()` | 仅 `port_kind() == value` 时有值。 |
| `effective_port(default_port)` | 显式端口，否则返回调用方给定的默认值。该数值本身不能保留“缺省/空端口”与“显式端口”的区别；做 authority 等价判断应使用 `http_authorities_equal`。 |
| `parse_http_authority(value, policy)` | 默认 `rfc` 保留 RFC 合法的 IPvFuture、空端口、零端口与前导零。`endpoint` 为严格端点配置策略，额外拒绝这四类输入；两者均拒绝 userinfo、zone 与越界端口。非法返回 `nullopt`。 |
| `parse_http_authority_host(value)` | 解析 `Host` 字段 authority 并返回借用的主机文本（IP-literal 保留方括号）。非法 authority 无值；语法上合法的空主机返回有值的空视图。 |
| `http_authorities_equal(left, right, default_port)` | 主机按大小写不敏感比较，端口先按 scheme 默认端口回填再比较。`default_port` 为 `std::nullopt` 表示无已知 scheme 默认值：此时缺省/空端口只与缺省/空端口相等，不等于任何显式端口（含 `:0`）。任一侧非法则不相等。 |
| `is_valid_http_serialized_origin(value)` | 校验 WHATWG 序列化 origin（`scheme://host[:port]`），不是通用 URI 或 origin 列表校验。 |

端口约定：本头所有端口输入与已解析端口输出均使用 `port_number`（受检整数，见 [`"ruvia/checked_integer.h"`](#api-checked-integer-h)），合法标准整数可直接传入，窄化前按原始宽度检查 `0..65535`，越界抛出 `std::invalid_argument`；无异常探测用 `port_number::try_from_value()`。零端口与缺省端口语义不同。

#### 8.1.2 `class http_origin_view`、`format_http_origin_authority` 与 `format_http_origin`

| 符号 | 语义 |
| --- | --- |
| `http_origin_options::host_` | 借用的 RFC 3986 `uri-host`，IP-literal 必须带方括号（如 `"[::1]"`）；存储须在源站值被使用期间存活且不变。 |
| `http_origin_options::port_` | 可选端口；缺省时回填 scheme 默认端口（`http` 80，`https` 443）。 |
| `http_origin_view(scheme, options)` | 按运行期 `http_scheme` 构造源站。非 `http` / `https` 的方案、空主机或非法主机语法抛 `std::invalid_argument`。 |
| `try_parse(value)` / `http_origin_view(value)` | 解析借用型 HTTP(S) origin（`"http://host[:port]"` 或 `"https://host[:port]"`，不含 userinfo、path、query 或 fragment），借用输入中的主机切片。省略端口或端口为空时使用默认值（HTTP 为 80，HTTPS 为 443）；非法时分别返回 `nullopt` 或抛 `std::invalid_argument`。 |
| `scheme()` / `host()` / `port()` / `operator==` | 访问器与源站语义等价比较（scheme、大小写无关主机 / IP 地址值与有效端口）；`host()` 只含 `uri-host`，端口由 `port()` 给出（已回填默认值）。 |
| `format_http_origin_authority(origin)` | 返回拥有型 RFC 3986 authority：保留 IP-literal 方括号，仅当端口不等于 scheme 默认端口时附加 `:port`。 |
| `format_http_origin(origin)` | 返回拥有型 `"<scheme>://<authority>"` 序列化 origin。方案和主机转小写，解码主机中非保留字符的百分号转义，省略默认端口（RFC 9110 §4.3.1、RFC 3986 §6.2.2.2）。IPv6 字面量按 RFC 5952 §§4–6 规范化；单独格式化 authority 仍保留主机原拼写。 |
| `http_uri_host_equals(left, right)` | 对已校验的 RFC 3986 主机（含 IP-literal 方括号）判定语义等价（reg-name 大小写不敏感、IP 字面量按规范地址值等价），用于同源/连接池键匹配。 |
| `http_uri_host_hash(host)` | 与 `http_uri_host_equals` 一致的 64 位哈希，仅用于候选桶筛选，最终同源判定须以 `http_uri_host_equals` 为准。 |

```cpp
ruvia::http_origin_view origin(ruvia::http_scheme::https, {.host_ = "example.com", .port_ = 8443});
std::string authority = ruvia::format_http_origin_authority(origin); // "example.com:8443"
std::string serialized = ruvia::format_http_origin(origin);          // "https://example.com:8443"
```

### 8.2 [`"ruvia/http_target_origin.h"`](../ruvia-http/include/ruvia/http_target_origin.h)
<a id="api-http-target-origin-h"></a>

RFC 9110 §7.4 目标源判定：服务器运行时提供连接事实（是否 TLS、对端是否可信网关），由已解析请求（任一 HTTP 版本，见 [`"ruvia/http_request.h"`](#api-http-request-h)）得出“接受 / 需按证书校验主机 / 421 Misdirected Request”。零分配。证书匹配本身与监听器行为属于 Web 层，见 [ruvia-web](ruvia-web.md)。

#### 8.2.1 类型与判定函数

| 符号 | 语义 |
| --- | --- |
| `http_target_origin_connection::secured_` | 请求经 TLS 安全连接到达。 |
| `http_target_origin_connection::trusted_gateway_` | 对端是受信网关（配置的反向代理），由其为目标 scheme/authority 担保，§7.4 豁免连接检查。 |
| `http_target_origin_action::accept` | 处理前无需在本连接上校验任何内容。 |
| `http_target_origin_action::verify_certificate` | 安全连接上的 `https` 目标：仅当本连接出示的证书对 `host()`（或 `address()`）有效时才处理。 |
| `http_target_origin_action::misdirected` | 本连接不能承载该目标：应答 `421 Misdirected Request`（RFC 9110 §15.5.20）。 |
| `http_target_host_kind::dns_name` | reg-name，已去掉绝对域名的单个末尾点。 |
| `http_target_host_kind::ipv4` / `ipv6` | IP 地址主机。 |
| `max_dns_name_size` | DNS 名最大长度 253。 |
| `action()` / `host_kind()` | 判定结果与主机种类；主机数据仅在 `verify_certificate` 时有意义。 |
| `host()` | `dns_name`：主机文本（已解码百分号编码的 unreserved 八位组，去掉单个末尾点，保留大小写）；`ipv4`/`ipv6` 为空。视图借用本对象内联存储（对象本身自包含，不依赖输入请求存活）；右值重载删除，禁止从临时结果取视图。 |
| `address()` | `ipv4`/`ipv6`：网络字节序地址（4 或 16 字节）；`dns_name` 为空。借用本对象，右值重载删除。 |
| `accepted()` / `misdirected()` | 构造对应判定。 |
| `dns_name(host)` | 把 `host` 复制进对象内部 253 字节内联存储构造 `verify_certificate`；空或超过 253 字节返回 `misdirected()`。 |
| `from_ip_address(kind, address)` | 复制地址字节；`kind` 非 `ipv4`/`ipv6` 或长度不符（4/16）返回 `misdirected()`。 |
| `plan_http_target_origin(request, connection)` | 判定规则见下。 |

`plan_http_target_origin` 规则（按顺序）：

- 受信网关：`accept`。
- 明文连接上的 `https` 目标（absolute-form scheme 或 HTTP/2 `:scheme`，大小写不敏感）：`misdirected`。
- 安全连接上 scheme 为 `https` 的目标（显式，或 origin-form / asterisk-form 隐含，RFC 9112 §3.3）：以 `:authority`（否则 `Host`）的主机构造 `verify_certificate`；IPvFuture 主机（证书无法命名）为 `misdirected`。
- 非网关连接上 `http`/`https` 之外的非空 scheme：`misdirected`。
- 其余均 `accept`：任一传输上的 `http` 目标、CONNECT 隧道目标（authority-form，或无 `:scheme` 的 HTTP/2 CONNECT）、空 authority 的目标（由服务器配置的默认值补全）。
- 不比较端口：证书命名主机而非端口。

### 8.3 [`"ruvia/http_proxy_forwarding.h"`](../ruvia-http/include/ruvia/http_proxy_forwarding.h)
<a id="api-http-proxy-forwarding-h"></a>

代理转发辅助：请求目标规范化、`Max-Forwards`（RFC 9110 §7.6.2）、`Connection` 提名字段与逐跳字段判定（RFC 9110 §7.6.1）、禁止出现在 trailer 中的字段名。字段视图类型来自 [`"ruvia/http_header.h"`](#api-http-header-h)，`http_header_field_source` / `http_header_range_view` 来自 [`"ruvia/http_header_views.h"`](#api-http-header-views-h)，方法枚举来自 [`"ruvia/http_message.h"`](#api-http-message-h)，`borrowed_text` 来自 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)。

#### 8.3.1 请求目标规范化

- 文本重载：将路径为空或以 `/` 开头的合法绝对 URI 转为 origin-form，保留原始查询（包括空查询 `?`）。路径为空时补 `/`；`OPTIONS` 且路径和查询都未指定时转为 `*`。`file:/path` 和 `file:///path` 均转换为 `/path`；HTTP(S)、WS(S) 和 FTP 仍要求非空主机。路径和查询按 `proxy_preserve_utf8` 检查。非法 authority（包括带用户信息的 `ws` / `wss` 目标）、片段、错误转义及无法无损转换的无根路径原样返回，不能把返回值当作已验证的目标；转发前须拒绝非法目标（[RFC 3986 §3](https://www.rfc-editor.org/rfc/rfc3986.html#section-3)、[RFC 9112 §3.2](https://www.rfc-editor.org/rfc/rfc9112.html#section-3.2)、RFC 6455 §3、RFC 8089 §2）。空目标、`/` 开头、`*`、`CONNECT` 方法以及其他形式原样保留。字符串方法先经 `classify_http_method` 分类。
- `http_request` 重载：authority-form 请求返回 `authority()`；否则返回 `path()` 并保留查询。将 HTTP/2、HTTP/3 普通请求的空路径转为 HTTP/1 目标时补 `/`，无查询的 `OPTIONS` 改用 `*`。两种重载均保留显式空查询，空路径加 `?` 得到 `/?`（RFC 3986 §6.2.3、RFC 9112 §3.2.4）。
- 返回拥有型字符串；可能因分配抛出 `std::bad_alloc`。
- 带 `storage` 参数的重载返回借用视图。路径和查询已相邻时直接借用输入，不修改 `storage`；需要补 `/` 或重新拼接时借用 `storage`。对应存储失效后不得继续使用视图。

#### 8.3.2 `Max-Forwards`

| 符号 | 语义 |
| --- | --- |
| `http_max_forwards_status::absent` | 无 `Max-Forwards` 字段。 |
| `http_max_forwards_status::valid` | 单个合法十进制值。 |
| `http_max_forwards_status::invalid` | 非法值或字段重复。 |
| `absent()` / `invalid()` / `valid(current)` | 静态工厂。 |
| `status()` / `is_absent()` / `is_valid()` / `is_invalid()` | 状态观察。 |
| `current()` | `valid` 时为收到的跳数并饱和到解析时的上限，否则为 `std::nullopt`。 |
| `exhausted()` | 收到合法的零跳数：代理须自行应答（TRACE/OPTIONS），不得再转发。收到正值但上限为零时不算耗尽。 |
| `decremented()` | 收到合法正值时，先减一再取不超过上限的结果（RFC 9110 §7.6.2）；其他情况返回 `std::nullopt`。 |
| `format_decremented()` | `decremented()` 的十进制文本；无值时返回空字符串。 |
| `parse_http_max_forwards_value(value, max_saturation)` | 去除首尾 OWS 后解析十进制数字，超过 `max_saturation` 时饱和为该值；非数字或空返回 `std::nullopt`。 |
| `parse_http_max_forwards(value, …)` | 单值版本：`valid` 或 `invalid`（不会是 `absent`）。 |
| `parse_http_max_forwards(headers, …)` | 遍历字段块（名称大小写不敏感）：无该字段为 `absent`，出现多于一行为 `invalid`，否则按单值解析。 |

#### 8.3.3 `class http_connection_nominated_fields` 与逐跳判定

| 符号 | 语义 |
| --- | --- |
| `http_connection_nominated_fields` | 固定容量借用 token 集合，按 ASCII 大小写不敏感去重，保留首次出现的原始拼写；解析不分配，不复制或小写化文本。输入 owner 必须保持存活且不变；`= delete` 重载拒绝临时拥有型字段容器 / 消息与 `initializer_list`（[`http_header_field_source`](#api-http-header-h)）。 |
| `capacity` / `max_input_bytes` | 上限见本节标题链接的头文件。超限处理见下表。 |
| `update(value)` | 解析一个 `Connection` 字段值（逗号分隔、成员首尾 OWS 被修剪）并并入集合；结果状态见下方状态表。 |
| `update_headers(headers)` | 按出现顺序对每个 `Connection` 行（名称大小写不敏感）调用 `update`，共享同一集合与累计预算。 |
| `status()` | 当前 `http_connection_fields_status`。 |
| `contains(name)` | 大小写不敏感地判断 token 是否被提名。 |
| `has_close()` / `has_keep_alive()` / `has_upgrade()` / `has_te()` | 是否出现 `close` / `keep-alive` / `Upgrade` / `TE`。 |
| `empty()` / `size()` / `tokens()` | token 集合；`tokens()` 借用本对象，右值重载删除。 |
| `non_standard_options()` | 不属于标准连接选项（见 `is_http_standard_connection_option`）的 token 的 ASCII 小写副本。 |
| `rebuild_connection_field(options)` | 生成转发用的 `Connection` 值：`options.upgrade_ == http_upgrade_field_policy::retain` 且提名了 `Upgrade` 时以 `Upgrade` 开头；`options.include_non_standard_` 时追加允许发送的非标准 token 的 ASCII 小写形式（`", "` 分隔）。不再提名端到端、分帧和路由等受保护字段；接收时仍按全部提名剥离字段（[RFC 9110 §7.6.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.6.1)）。可能返回空串。 |
| `parse_http_connection_nominated_fields(...)` | 以默认构造的集合调用 `update(value)` 或 `update_headers(headers)` 后返回；左值来源标注 `RUVIA_LIFETIMEBOUND`，临时拥有型来源与 `initializer_list` 重载 `= delete`。 |
| `is_http_hop_by_hop_field_name(name)` | 转发时移除的逐跳字段：`Connection`、`Keep-Alive`、`Proxy-Connection`、`TE`、`Transfer-Encoding`、`Trailer`、`Upgrade`、`Proxy-Authenticate`、`Proxy-Authorization`、`Proxy-Authentication-Info`（大小写不敏感）。`Authentication-Info` 仍为端到端字段。 |
| `is_http_standard_connection_option(option)` | `close` 或上述逐跳字段名（含 `keep-alive`）。 |
| `is_http_hop_by_hop_or_nominated_field(name, nominated, upgrade)` | 协议逐跳字段或被 `Connection` 提名的字段；`upgrade == http_upgrade_field_policy::retain` 且已提名 `Upgrade` 时，`Upgrade` 本身不视为待剥离。 |
| `is_http_hop_by_hop_trailer_field(name, nominated)` | trailer 字段是否为逐跳或被提名字段。 |
| `is_forbidden_http_request_trailer_field_name` / `is_forbidden_http_response_trailer_field_name` | 字段名是否不得出现在请求 / 响应 trailer 中（RFC 9110 §6.5.1）；HTTP/1 chunked、HTTP/2、HTTP/3 的 trailer 收发校验使用同一规则。名称一律按 ASCII 大小写不敏感比较，完整清单见下文。 |

`http_connection_fields_status` 是 `Connection` 解析结果的唯一权威状态（`capacity`、`max_input_bytes` 与空成员上限只在此处定义）：

| 状态 | 进入条件 |
| --- | --- |
| `valid`（0） | 迄今所有 `update` 的成员都是合法字段名 token，且未触及下列任一上限。 |
| `invalid`（1） | 某个非空成员不是合法字段名 token。 |
| `budget_exceeded`（2） | 三个相互独立的上限之一被超出：所有 `update` 累计输入字节将超过 `max_input_bytes`（16384）——在解析该值前判定，该值不并入任何 token；不同 token 数将超过 `capacity`（128），重复 token 不计数；单次 `update`（即一个字段值）内的空成员超过 32 个。 |

- **粘滞**：一旦离开 `valid`，后续 `update` / `update_headers` 为无操作，只有新建对象才能重新开始。
- **部分结果不可用**：失败时集合与 `has_*()` 可能已含失败字段值中失败点之前的 token；观察器与 `is_http_hop_by_hop_or_nominated_field` / `is_http_hop_by_hop_trailer_field` 不检查 `status()`。转发方必须先拒绝任何非 `valid` 状态，不能只使用已解析前缀。

两个 trailer 判定函数的完整禁止集合（名称均按 ASCII 大小写不敏感比较，不在集合中的名称返回 `false`）：

- 请求与响应共同禁止：`Host`、`Content-Length`、`Transfer-Encoding`、`Connection`、`Content-Encoding`、`Content-Type`、`Content-Language`、`Content-Location`、`Link`、`Accept`、`Accept-Charset`、`Accept-Encoding`、`Accept-Language`、`Accept-Patch`、`Accept-Query`、`Cookie`、`Date`、`Early-Data`、`Expect`、`If-Match`、`If-Modified-Since`、`If-None-Match`、`If-Range`、`If-Unmodified-Since`、`Range`、`Upgrade`、`Authorization`、`TE`、`Trailer`、`Proxy-Authorization`、`Keep-Alive`、`Set-Cookie`、`Max-Forwards`、`Cache-Control`、`CDN-Cache-Control`、`Content-Range`、`Proxy-Connection`、`Proxy-Authenticate`、`User-Agent`、`Forwarded`、`Referer`、`Via`、`Alt-Svc`、`Alt-Used`、`Capsule-Protocol`、`Priority`、`Want-Content-Digest`、`Want-Repr-Digest`。后两者是摘要偏好，实际摘要 `Content-Digest`、`Repr-Digest` 仍可用在 trailer 中，生成时与首部一样要求字节序列字典（RFC 9530 §§2–4）。
- 仅限首部的字段不会因消息方向改变而获准进入 trailer（RFC 9110 §§6.3、6.5.1）。两向还禁止：
  - `From`、`Vary`、`Age`、`Expires`、`Retry-After`、`Server`、`Allow`、`Last-Modified`、`Location`、`WWW-Authenticate`、`Pragma`、`Warning`、`Content-Disposition`。
  - `Origin`、`Access-Control-Request-Headers`、`Access-Control-Request-Method`、`Access-Control-Allow-Origin`、`Access-Control-Allow-Credentials`、`Access-Control-Allow-Methods`、`Access-Control-Allow-Headers`、`Access-Control-Max-Age`、`Access-Control-Expose-Headers`。
  - `Sec-WebSocket-Key`、`Sec-WebSocket-Accept`、`Sec-WebSocket-Version`、`Sec-WebSocket-Protocol`、`Sec-WebSocket-Extensions`（RFC 6455 §4.3）。
- 请求和响应 trailer 均可带单个 `ETag`，不能与初始头中的 `ETag` 重复。请求额外禁止 `Accept-Ranges`、`Authentication-Info`、`Proxy-Authentication-Info`；响应 trailer 可带 `Accept-Ranges`，以及认证方案明确允许的 `Authentication-Info`、`Proxy-Authentication-Info`（RFC 9110 §§5.3、8.8.3、14.3、11.6.3、11.7.3）。
- 响应额外禁止 `X-Frame-Options`、`Referrer-Policy`、`Clear-Site-Data`、`X-XSS-Protection`、`Permissions-Policy`、`X-Content-Type-Options`、`Content-Security-Policy`、`Strict-Transport-Security`、`Content-Security-Policy-Report-Only`。

### 8.4 [`"ruvia/http_client_ip.h"`](../ruvia-http/include/ruvia/http_client_ip.h)
<a id="api-http-client-ip-h"></a>

无状态客户端 IP 提取器：当直连对端属于受信代理集合时，按优先级从 `Forwarded`（RFC 7239）、逗号列表型（`X-Forwarded-For`）或单 IP 型转发头解析真实客户端地址，并可选提取 `X-Forwarded-Proto` / `Forwarded` 的 `proto`。Web 层 `trusted_proxy_config` 如何构造该提取器见 [ruvia-web](ruvia-web.md)。

#### 8.4.1 选项与结果

| 符号 | 语义 |
| --- | --- |
| `http_forwarded_header_kind::auto_detect` | 按名称推断：`Forwarded` → `rfc7239_forwarded`，`X-Forwarded-For` → `comma_separated_list`，其余 → `single_ip`。 |
| `http_forwarded_header_kind::rfc7239_forwarded` | 按收到的顺序合并 `Forwarded` 字段行，带引号字符串内的行间逗号属于值，不分隔代理跳（RFC 9110 §5.2、RFC 7239 §7.1）。解码 quoted-pair 后读取 `for=` 节点与 `proto=` 方案。参数须为完整的 `token=token` 或 `token=quoted-string`；逗号两侧可留空白，接收时也兼容分号两侧的空格和水平制表符。生成时分号两侧不得加空白，收发均不接受等号两侧的空白。跳过逗号列表的空成员；畸形元素（包括同一元素中重复的参数名、引号未闭合、`host` 不符合 Host 语法或 `by` 不是合法节点）整跳视为未知，不采用其地址或协议，也不跨过它采用更早的地址。参数名不区分大小写，扩展参数也不得重复（[RFC 7239 §4](https://www.rfc-editor.org/rfc/rfc7239.html#section-4)）。 |
| `http_forwarded_header_kind::comma_separated_list` | 逗号分隔的节点地址列表（`X-Forwarded-For` 形态）。接受 IPv4、裸 IPv6 和方括号 IPv6；IPv4 和方括号 IPv6 可附 1–5 位十进制端口（0–65535）。不接受作用域标识。畸形节点按未知跳处理，不跳过。 |
| `http_forwarded_header_kind::single_ip` | 必须恰好一行、仅含一个符合上述地址规则的节点；地址属于受信代理时不采用。 |
| `http_forwarded_header_spec` | 一个转发头名称与种类；接受视图、`const char*`（`nullptr` 安全规整为空名称，随后在构造提取器时以 `std::invalid_argument` 拒绝）、`const std::string&`（复制名称）或右值 `std::string&&`（零复制移入）。 |
| `http_client_ip_options::enabled_` | 关闭时 `resolve` 始终返回对端地址。 |
| `trusted_proxies_` | 按 [`ip_cidr::try_parse`](#api-ip-address-h) 解析受信代理地址或 CIDR。要求主机位为零，不接受 IPv6 zone；不自动扩大受信网段。 |
| `forwarding_headers_` | 按优先级排列的转发头；为空时默认 `{"X-Forwarded-For", "Forwarded"}`。 |
| `trust_x_forwarded_proto_` | 是否在受信转发头命中时提取 `X-Forwarded-Proto` 作为客户端到达 `scheme_`（单值应用于边缘受信网关，多值与右侧受信代理跳对齐，防止客户端伪造前置 `X-Forwarded-For` 导致 `https` 被静默降级为缺省 `http`）。 |
| `http_client_ip_result::address_` / `address()` | 解析出的客户端地址（IPv4 映射地址已规范化为 IPv4）。 |
| `from_forwarded_header_` / `from_forwarded_header()` | 结果是否来自转发头。 |
| `scheme_` / `scheme()` | 转发头给出的 `http` / `https`；无可信来源时为空。 |
| `operator==` | 逐成员默认比较。 |

#### 8.4.2 `class http_client_ip_extractor`

| 成员 | 语义 |
| --- | --- |
| 默认构造 | 禁用的提取器（`enabled() == false`）。 |
| `http_client_ip_extractor(config)` | 编译选项（提供 `const&` 复制与 `&&` 移动两个重载）。受信代理项不是合法 IP/CIDR、转发头名称不是合法 HTTP 字段名，或 `http_forwarded_header_kind` 非法枚举值时抛 `std::invalid_argument`。 |
| `enabled()` / `trust_x_forwarded_proto()` | 对应选项。 |
| `empty()` | 禁用或没有受信代理时为 `true`（此时 `resolve` 不会读取转发头）。 |
| `is_trusted_proxy(address)` | 地址是否落入任一受信 CIDR（IPv4 块也匹配 `::ffff:a.b.c.d`）；文本重载解析失败返回 `false`。 |
| `resolve(peer_ip, headers)` | 对端不受信、提取器禁用或为空时返回对端地址（`from_forwarded_header_ == false`）。否则按优先级取第一个存在且能给出结果的转发头：从右向左跳过受信代理跳，取最右的不受信跳为客户端；该跳地址不可解析时回退到其右侧最近的受信代理地址；所有跳都受信时取最左跳。全部转发头都无结果时返回对端地址。只给出 scheme 而无地址时以对端地址补全。 |
| `resolve(std::string_view peer_ip, headers)` | 对端文本无法解析时返回 `std::nullopt`，否则同上。 |

`X-Forwarded-Proto` 在 `trust_x_forwarded_proto_` 开启且命中的转发头种类为 `comma_separated_list`（名称为 `X-Forwarded-For`）或 `single_ip` 时参与：若 `X-Forwarded-Proto` 仅有单个合法协议值（`http` / `https`），作为边缘网关终止协议采纳；若含多个逗号分隔项，则从右向左与受信代理跳数对齐取客户端入站跳的协议（项数不足或语法非法时不采信）。对象构造后无状态，可在多线程中并发调用 `const` 成员。

### 8.5 [`"ruvia/proxy_protocol.h"`](../ruvia-http/include/ruvia/proxy_protocol.h)
<a id="api-proxy-protocol-h"></a>

[HAProxy PROXY protocol](https://www.haproxy.org/download/2.9/doc/proxy-protocol.txt) v1/v2 的 Sans-I/O 单遍增量解析器，用于一条连接的开头。结果使用 [`"ruvia/decode_step.h"`](#api-decode-step-h) 的 `decode_step` 三态，地址使用 [`"ruvia/ip_address.h"`](#api-ip-address-h) 的 `ip_endpoint`。监听器强制前缀的启用方式见 [ruvia-web](ruvia-web.md)。

#### 8.5.1 类型与常量

| 符号 | 语义 |
| --- | --- |
| `proxy_protocol_version::v1` / `v2` | 文本行格式（§2.1）/ 二进制格式（§2.2）。 |
| `proxy_protocol_command::local` | v2 LOCAL：代理自身发起的连接（如健康检查），接收方保留真实端点。 |
| `proxy_protocol_command::proxy` | 代转客户端连接；v1 恒为 `proxy`。 |
| `proxy_protocol_transport::unspecified` | UNSPEC 传输；v1 `UNKNOWN`。 |
| `proxy_protocol_transport::stream` | 流式（TCP）；v1 `TCP4`/`TCP6`。 |
| `proxy_protocol_transport::datagram` | 数据报（UDP），仅 v2。 |
| `proxy_protocol_tlv` | 一个 v2 TLV：`type_` 与原始 `value_`；`value_` 借用解析器缓冲。 |
| `max_v2_header_bytes_` | 整个 v2 头（16 字节固定部分 + 地址块 + TLV）的上限，默认 4096，必须至少 52（容纳 AF_INET6 地址块 16 + 36 字节）。v1 行始终限制在规范最大 107 字节（含 CRLF）。 |
| `version()` / `command()` / `transport()` | 头字段；v2 `LOCAL` 忽略传输字段，返回 `unspecified`。 |
| `source()` / `destination()` | PROXY 命令 + AF_INET/AF_INET6 + stream 或 datagram（v1 `TCP4`/`TCP6`）时为原始客户端与其到达的目标；LOCAL、v1 `UNKNOWN`、AF_UNSPEC、AF_UNIX 与 UNSPEC 传输为 `std::nullopt`，接收方应保留真实连接端点（§2.1、§2.2）。 |
| `tlvs()` | 已知地址族的 v2 PROXY 头地址块之后的全部 TLV，原始、按线上顺序；v1、LOCAL（地址块不透明）与 AF_UNSPEC（地址长度未知）为空。借用产生它的解析器，右值重载删除。 |

`proxy_protocol_parse_error` 逐项（任一错误都使解析器以 fail-closed 进入失败态）：

| 枚举值 | 含义 |
| --- | --- |
| `invalid_signature` | 首字节既不是 v1 `"PROXY "` 也不是 12 字节 v2 签名的开头。 |
| `v1_invalid_line_ending` | §2.1：CR 后不是 LF，或出现裸 LF。 |
| `v1_line_too_long` | §2.1：107 字节内没有 CRLF。 |
| `v1_unsupported_protocol` | 协议不是 `TCP4`、`TCP6` 或 `UNKNOWN`。 |
| `v1_invalid_fields` | 不是四个以单空格分隔的字段。 |
| `v1_invalid_address` | 不是所声明地址族的规范文本。 |
| `v1_invalid_port` | 不是 `0..65535` 且无前导零的十进制数。 |
| `v2_unsupported_version` | §2.2：版本半字节不是 2。 |
| `v2_unassigned_command` | 命令半字节未分配。 |
| `v2_unassigned_address_family` | 地址族半字节未分配。 |
| `v2_unassigned_transport` | 传输协议半字节未分配。 |
| `v2_header_too_large` | 长度超过 `max_v2_header_bytes_`。 |
| `v2_short_address_block` | PROXY 命令的长度不足以覆盖其地址块。 |
| `v2_tlv_overrun` | TLV 头或值越过头尾。 |

`proxy_protocol_parse_result` 三态：`decode_need_input`（输入全部被消费，需更多字节）、`decode_complete`（头完整）、`proxy_protocol_parse_failure`（`error()` 给出上表枚举）。`consumed_bytes()` 只计头字节，绝不越过头尾，调用方把 `input[consumed_bytes()..]` 交给下一协议；失败时为 0，且不留下可复用的字节。

#### 8.5.2 `class proxy_protocol_parser`

| 成员 | 语义 |
| --- | --- |
| 构造 | `max_v2_header_bytes_ < 52` 抛 `std::invalid_argument`。 |
| 拷贝 / 移动赋值 | 删除。移动构造 `noexcept`：新对象接管解析进度及 TLV 视图借用的缓冲，已有 TLV 视图继续有效。源对象自动 `reset()` 回到干净的 `active` 初始态，可直接复用或析构。 |
| `parse(input) &` | 以任意切分的块喂入字节；每字节只扫描一次，只缓冲头字节。首字节必须开始 v1 或 v2 签名，不对其他输入透传。非法或超限输入返回失败并使解析器进入 `codec_state::failed`；缓冲分配抛异常时同样进入 failed 后传播异常。解析器非 `active` 时调用抛 `std::logic_error`。右值重载删除，避免在临时解析器上解析后视图悬垂。 |
| `state()` | `active` / `finished` / `failed`（见 [`"ruvia/decode_step.h"`](#api-decode-step-h)）。 |
| `header()` | 仅 `finished` 时可用，否则抛 `std::logic_error`。视图在 `reset()` 或析构前有效；右值重载删除。 |
| `reset()` | 唯一离开 finished / failed 的途径。 |

- **缓冲回收**：头部完成且无 TLV、解析失败或重置时，归还超过 4 KiB 的暂存缓冲。有 TLV 的头部保留视图借用的存储。`LOCAL` 或 `AF_UNSPEC` 的 v2 数据块直接跳过，不拷贝。

```cpp
ruvia::proxy_protocol_parser parser;
auto step = parser.parse(bytes);
if (step.holds<ruvia::decode_complete>()) {
    const auto& header = parser.header();
    auto rest = bytes.subspan(step.consumed_bytes()); // 交给 TLS / HTTP
}
```

### 8.6 [`"ruvia/http_client_redirect.h"`](../ruvia-http/include/ruvia/http_client_redirect.h)
<a id="api-http-client-redirect-h"></a>

出站 HTTP 重定向协议辅助：按 RFC 9110 §15.4 改写方法与正文处置、分类 authority 是否同源、把 `Location` URI-reference 解析为拥有型 `http`/`https` 目标。不含传输策略：重定向次数、跨源授权、连接选择与重试由外部 I/O 运行时负责（Web 客户端策略见 [ruvia-web](ruvia-web.md)）。

#### 8.6.1 请求改写规划

| 符号 | 语义 |
| --- | --- |
| `preserve` | 保留原方法和表示内容。 |
| `drop_content` | 保留方法，丢弃表示内容及相关字段（RFC 9110 §15.4）。 |
| `get_without_content` | 改为 `GET`，丢弃表示内容及相关字段。 |
| `plan_http_client_redirect_request(method, status)` | `303` 对 `HEAD` 返回 `drop_content`、对其他方法返回 `get_without_content`；`301`/`302` 对 `POST` 返回 `get_without_content`；其余返回 `preserve`。同步比较区分大小写，不保存或复制方法。 |

#### 8.6.2 同源分类

| 枚举值 | 含义 |
| --- | --- |
| `same_origin` | `authority` 的主机与有效端口（按 `origin.scheme()` 默认端口回填）与 `origin` 一致。 |
| `different_origin` | 合法但主机或端口不同。 |
| `invalid_authority` | `authority` 语法非法。 |

比较规则：IPv6 字面量按地址比较（与零压缩、前导零或内嵌 IPv4 尾部写法无关）；其他主机按 URI 大小写与百分号编码等价规则比较；不做 DNS 解析。

#### 8.6.3 目标解析

| 符号 | 语义 |
| --- | --- |
| `invalid_current_target` | `current_target_` 不是合法 origin-form 目标。 |
| `invalid_location` | `Location` 不是合法 URI-reference（包括非法转义、authority、路径、查询或片段）。HTTP(S)、WS(S) 和 FTP 都要求 `//` 和非空主机。HTTP(S) 和 WS(S) 不能带 userinfo；WS(S) 还禁止片段，包括末尾空 `#`（[RFC 6455 §3](https://www.rfc-editor.org/rfc/rfc6455.html#section-3)）。 |
| `unsupported_scheme` | 目标合法但不是 `http`/`https`，包括合法的 `ws`/`wss`。其余 scheme 按 RFC 3986 通用 URI 语法检查，不套用 HTTP 端口范围或 userinfo 限制。 |
| `current_target_` / `location_` | 当前请求的 origin-form 目标与 `Location` 字段值（借用）。 |
| `target()` | 目标源站上的 origin-form 目标（拥有，借用视图）；空路径补 `/`，保留查询。 |
| `has_path()` | URI-reference 解析后的路径是否非空，不计 `target()` 补出的 `/`。例如 `//host` 与 `//host/` 的 `target()` 都为 `/`，但只有后者 `has_path()` 为真。发送 `OPTIONS` 时须区分两者（RFC 9110 §4.2.3）。 |
| `take_target() && noexcept` | 移交目标字符串，不复制堆上字节；源目标为空，源站与跨源判定不变。 |
| `scheme()` / `host()` / `port()` | 目标源站；`host()` 为 `uri-host`，IP-literal 保留方括号，与 `http_origin_view` 工厂契约一致；`take_host() && noexcept` 移出主机字符串并把内部 `host_` 置空。 |
| `cross_origin()` | scheme/host/port 三元组任一与请求源站不同即为 `true`；按 RFC 9110 §15.4 与 Fetch 规范，I/O 所有者跟随前须丢弃凭据（`Authorization`、`Proxy-Authorization`、不属于新源站的 Cookie）。 |
| `origin()` | 由 `host()` 构造的 `http_origin_view`，借用本对象存储，仅在本对象存活且尚未调用 `take_host() &&` 期间有效；若先前已通过 `std::move(r).take_host()` 移走主机，再调用 `r.origin()` 会因空主机在构造 `http_origin_view` 时抛 `std::invalid_argument`（故非 `noexcept`）。右值重载删除。 |
| `resolve_http_client_redirect_target(origin, options)` | 去除 `Location` 首尾 OWS 并剥离片段后，按 RFC 3986 相对 `origin` 与 `current_target_` 解析；不同 http/https 源站是成功分支，由 `cross_origin()` 分类，I/O 所有者在其上实施跨源策略（剥离凭据、拒绝 TLS 降级）。可因分配抛出。 |

示例：[`examples/http_client.cpp`](../examples/http_client.cpp) 解析并接管下一跳的请求目标。

### 8.7 [`"ruvia/http_connection_advertisement.h"`](../ruvia-http/include/ruvia/http_connection_advertisement.h)
<a id="api-http-connection-advertisement-h"></a>

HTTP/2、HTTP/3 共用的连接通告值：RFC 8336 / RFC 9412 `ORIGIN` 与 RFC 7838 `ALTSVC` 的拥有型结果与 Sans-I/O 编解码。编码器先校验限制再分配，直接写入最终拥有结果。源站权威性与连接合并需要运行时的 TLS 身份，不在此判定；连接如何发送/接收这些帧见 [`"ruvia/http2_connection.h"`](#api-http2-connection-h) 与 [`"ruvia/http3_connection.h"`](#api-http3-connection-h)。

#### 8.7.1 类型与编解码

| 符号 | 语义 |
| --- | --- |
| `http_origin_advertisement::origins_` | 解码出的合法序列化源站，线上顺序。 |
| `http_alternative_service_advertisement` | `stream_id_`：所在流；`origin_`：流 0 时的显式源站，请求流上为空（继承请求源站）；`field_value_`：`Alt-Svc` 字段值（传输权威性与缓存策略在外部）。 |
| 拷贝/移动 | 两个值类型的拷贝赋值在分配失败时保留两端原值；移动不分配。 |
| `malformed_payload` | 载荷截断：长度前缀不完整或长度超出剩余字节。 |
| `invalid_origin` | 编码输入或 ALTSVC 非空来源不符合 ASCII 来源语法，包括主机含 URI 不允许的字符（RFC 6454 §6.2）。 |
| `invalid_field` | `ALTSVC` 字段值含非法字节，或生成时带首尾空格、制表符或不符合 [`Alt-Svc` 通告语法](#api-http-alt-svc-h)。解码保留原值（包括首尾 SP、HTAB），可交给 `parse_http_alt_svc` 逐项解析。 |
| `invalid_stream` | ALTSVC 流号与源站不匹配（流 0 必须带 origin，非 0 流必须不带）或超过 31 位。 |
| `limit` | 编码结果超过帧载荷上限。 |
| `output_too_small` | 有界编码输出缓冲 `output` 容量小于编码后的载荷字节数（不修改缓冲剩余部分，调用方可先用 `*_payload_size` 测量）。 |
| `decode_http_origin_advertisement(payload)` | 解码 ORIGIN 载荷（2 字节长度前缀的条目序列）；忽略非法序列化源站和 `https://*.example.org` 等通配名称，保留其余条目。发送时拒绝这些条目（`invalid_origin`）。截断条目使整个载荷被拒绝（`malformed_payload`）。 |
| `http_origin_payload_size(origins, max_payload_bytes = 16384) noexcept` | 零分配测量 `ORIGIN` 载荷字节数；`origins` 为同步消费的 [`argument_list<std::string_view>`](#api-borrowed-text-h)（接受 `{...}` 花括号列表与临时容器）。任一源站非法返回 `invalid_origin`，总长超过 `max_payload_bytes` 返回 `limit`。 |
| `encode_http_origin_payload(output, origins, max_payload_bytes = SIZE_MAX) noexcept` | 零分配向 `output` 写入 `ORIGIN` 载荷并返回写入字节数；校验与 `origins` 借用同上，`output` 容量不足返回 `output_too_small`。 |
| `encode_http2_origin_frame(origins, max_frame_size = 16384)` | 编码完整 HTTP/2 `ORIGIN` 帧（9 字节帧头，类型 0xc，流 0）；任一源站非法返回 `invalid_origin`，载荷超过 `min(max_frame_size, 2^24-1)` 返回 `limit`。 |
| `decode_http2_alternative_service(stream_id, payload)` | 解码 HTTP/2 `ALTSVC` 载荷，错误见上表。 |
| `http2_alternative_service_payload_size(stream_id, origin, field_value, max_frame_size = 16384) noexcept` | 零分配测量 HTTP/2 `ALTSVC` 载荷字节数；按流号、源站、字段值、长度上限顺序校验。 |
| `encode_http2_alternative_service_payload(output, stream_id, origin, field_value, max_frame_size = 16384) noexcept` | 零分配向 `output` 写入 HTTP/2 `ALTSVC` 载荷并返回写入字节数；`output` 容量不足返回 `output_too_small`。 |
| `encode_http2_alternative_service_frame(stream_id, origin, field_value, max_frame_size = 16384)` | 编码完整 HTTP/2 `ALTSVC` 帧；校验顺序为流号、源站、字段值、长度上限。 |

4 个 `*_payload_size` / `encode_*_payload` 测量与有界缓冲编码函数均为零分配 `noexcept`；其余 4 个返回拥有型容器的编解码函数不抛协议异常，仅可能因分配抛出 `std::bad_alloc`。

### 8.8 [`"ruvia/http_priority.h"`](../ruvia-http/include/ruvia/http_priority.h)
<a id="api-http-priority-h"></a>

RFC 9218 可扩展优先级：`Priority` 字段（RFC 9651 Dictionary）解析与编码、HTTP/2 `PRIORITY_UPDATE` 帧编解码，以及受检的 `http_priority_urgency`。

#### 8.8.1 类型

| 符号 | 语义 |
| --- | --- |
| `http_priority_urgency` | RFC 9218 §4.1 urgency，值域 `0..7`，默认构造为 `3`；平凡可复制，大小等于 `std::uint8_t`。策略类型属实现细节；可用操作为 `checked_integer` 提供的全部操作：本地整数可隐式构造，窄化前检查，越界抛 `std::invalid_argument`（"HTTP priority urgency must be between 0 and 7"）；`try_from_value()` 无异常探测；`value()` 取整数；比较运算。不隐式接受浮点或枚举，也不隐式转换回整数。 |
| `http_priority` | 生效优先级：`urgency_` 默认 3，`incremental_` 默认 `false`。 |
| `http_priority_fields` | 解析后的参数，缺省参数保持 `std::nullopt`（供中介合并响应参数）。 |
| `request_priority()` | 用默认值回填缺省参数。 |
| `http_priority_error::invalid_syntax` | 结构化字段语法错误。 |
| `http_priority_error::invalid_value` | PRIORITY_UPDATE 被优先元素 ID 为 0，或编码时流号为 0 / 超过 31 位。 |
| `http_priority_error::invalid_frame` | PRIORITY_UPDATE 载荷不足 4 字节。 |
| `http_priority_error::output_too_small` | 输出缓冲不足。 |
| `http_priority_update` | 解码的 PRIORITY_UPDATE：`element_id_` 被优先流号，`push_` 对偶数 ID（服务器推送流）为 `true`，`fields_` 为优先级参数。 |

接收端按 RFC 9218 §4 忽略越界或类型不符的对端参数，不套用本地构造的异常规则。
写出 `Priority` 字典时，成员之间以逗号和一个空格分隔。

#### 8.8.2 自由函数

| 函数 | 语义 |
| --- | --- |
| `parse_http_priority(value)` | 解析一个 Dictionary：未知成员、参数类型不符与越界值被忽略；语法错误或超出结构化字段上限时返回 `invalid_syntax`。每个字典最多 1024 个成员，每个内层列表最多 256 项，每个项或内层列表各自最多 256 个参数。 |
| `parse_http_priority(headers)` | 按线上顺序读取全部 `Priority` 字段行，不分配；后出现的成员覆盖先前成员（包括非法值）。 |
| `encode_http_priority(output, fields)` | 写入 `u=N`（整数 `0..7`）、`i`（`true`）或 `i=?0`（`false`），缺省参数省略。新生成字段也检查这些类型和范围，允许未知扩展。返回写入字节数，缓冲不足返回 `output_too_small`（不写入）；返回 0 时省略 `Priority` 首部。 |
| `format_http_priority(fields)` | 返回与 `encode_http_priority` 相同文本的拥有型 `std::string`（全缺省时为空串）；仅可能因分配抛出 `std::bad_alloc`。 |
| `decode_http2_priority_update(payload)` | 解码 HTTP/2 `PRIORITY_UPDATE` 载荷（4 字节被优先流号 + Priority 字段值）；错误见上表，字段值错误透传。 |
| `encode_http2_priority_update(output, stream_id, fields)` | 写入完整帧（9 字节帧头 + 4 字节流号 + 字段值），返回总字节数；流号非法返回 `invalid_value`，缓冲不足返回 `output_too_small`。 |

```cpp
auto parsed = ruvia::parse_http_priority("u=2, i");
if (parsed) {
    ruvia::http_priority effective = parsed->request_priority(); // urgency 2, incremental true
}
ruvia::http_priority_fields local{.urgency_ = 2, .incremental_ = true};
```

### 8.9 [`"ruvia/http_uri.h"`](../ruvia-http/include/ruvia/http_uri.h)
<a id="api-http-uri-h"></a>

DNS 名称原语、`host[:port]` 分隔符拆分与零拷贝 HTTP(S)/WS(S) URL 拆解。

| 公开入口 | 契约 |
| --- | --- |
| `http_request_target_policy` | 请求目标、URL 与重定向路径/查询/片段语法策略：`strict_rfc3986`（默认，仅接受 RFC 3986 字符与良构百分号转义）或 `proxy_preserve_utf8`（反向代理兼容策略，保留可见 ASCII 与良构 UTF-8 序列，仍拒绝控制字节、空白、`#`、`\`、非法转义与路径编码 NUL `%00`）；scheme、authority 与 CONNECT 目标始终遵循严格 RFC 3986 / RFC 9110。 |
| `is_valid_dns_domain_name(name)` | ASCII LDH 域名，标签 1–63 字节、总长至多 253；拒绝根点、空标签、首尾连字符、Unicode 与百分号转义；IDNA 与公共后缀策略由调用方负责。 |
| `is_dns_subdomain_of(host, domain)` | 前置条件：两者均为已校验域名（本函数不校验）。按标签边界、ASCII 大小写不敏感匹配严格子域；相同名称不是子域。 |
| `normalize_http_url(value, options, parse_options)` | 解析 HTTP(S)/WS(S) URL，返回拥有型字符串；非法输入返回 `std::nullopt`。将 scheme 和 ASCII 主机名转为小写，主机中的非保留字符先解码再折叠大小写，其他主机转义统一为大写 `%XX`。IPv6 字面量按 RFC 5952 §§4–6 压缩零组、去除前导零，保留方括号。空路径补 `/`，按 RFC 3986 §6.2.2.3 消除完整的字面 `.`、`..` 路径段，不解码 `%2e`，不合并重复斜杠，不改写查询。默认去掉 DNS 主机名的根点及默认端口，保留 HTTP(S) 片段；可分别关闭。非 DNS 注册名保留尾点，例如 `127.0.0.1.` 不会变为 IPv4 字面量，`example.test..` 不会逐次缩短。`preserve_fragment_ = false` 也不接受带片段的 WS(S) URL。 |
| `split_uri_host_port(value, host, port, has_port)` | 借用拆分 RFC 3986 `host [":" port]`，保留 IP-literal 方括号；只校验分隔符，不校验 host / port 语法，不替代 authority 校验。拒绝不配对或不在开头的方括号、`]` 后除 `:` 外的字节、port 中的 `:` / `[` / `]`；空 host / port 可表示。成功时输出借用 `value`，失败返回 `false` 且输出未指定。`borrowed_text` 拒绝拥有字符的临时字符串。 |
| `http_url_parse_options` | URL 解析双策略组合：`authority_policy_`（默认 `http_authority_policy::rfc`）与 `request_target_policy_`（默认 `http_request_target_policy::strict_rfc3986`）。 |
| `parse_http_url(value, policy = rfc)` / `parse_http_url(value, options)` | 零分配拆解完整 URL：scheme 须为 `http` / `https` / `ws` / `wss`（ASCII 大小写不敏感）且后接 `//`；authority 按 `policy` / `options.authority_policy_` 经 [`parse_http_authority`](#api-http-authority-h) 解析（拒绝 userinfo 与 IPv6 zone，`endpoint` 严格策略见 8.1）；path、query、fragment 在 `strict_rfc3986` 下只接受 RFC 3986 ASCII 字符（pchar 与 `/`，query / fragment 另含 `?`）及良构百分号转义，在 `proxy_preserve_utf8` 下额外允许良构非 ASCII UTF-8 字节（两种策略均拒绝控制字节、裸空白、`\`、畸形转义与 path 中的 `%00`）。不做解码或点段归一化。语法违规或任一策略枚举值非法均返回 `std::nullopt`。 |
| `http_url_view` | 只能由 `parse_http_url` 产生。`scheme()` / `authority_text()` 为原始拼写（保留大小写与端口数字），`authority()` 为已解析 authority（右值重载删除），无重复解析。 |
| `path()` / `has_path()` | 路径切片；缺省路径读取为静态 `"/"`，`has_path()` 区分是否实际存在。 |
| `query()` / `fragment()` | `std::nullopt` 表示缺省，空视图表示显式的 `?` / `#`。HTTP(S) 片段被校验但不进入请求目标；解析 WS(S) 时拒绝任何裸 `#`（包括空片段），不影响 `%23`（RFC 6455 §3）。 |
| `target()` | 两片按序拼接即 origin-form target：有路径时为原始 path（含 `?query`）与空片；缺省路径时为静态 `"/"` 与原始 `?query`（无 query 时为空片）。不分配输入中不存在的连续字符串。 |

- **寿命**：所有非缺省切片借用原始输入；`borrowed_text` 拒绝临时拥有型字符串。

### 8.10 [`"ruvia/http_alt_svc.h"`](../ruvia-http/include/ruvia/http_alt_svc.h)
<a id="api-http-alt-svc-h"></a>

RFC 7838 §3 `Alt-Svc` 响应字段的纯 Sans-I/O 协议解析（不含时钟、缓存淘汰或连接拨号策略）。HTTP/2 `ALTSVC` 帧编解码见 [`"ruvia/http_connection_advertisement.h"`](#api-http-connection-advertisement-h)。

本地生成响应字段或 HTTP/2 `ALTSVC` 帧时，值只能为小写 `clear` 或非空的替代服务列表，如 `h3=":443"; ma=3600, h2="edge.example:8443"`。每项须有规范编码的 ALPN 标识和带引号的 `[主机]:端口`，端口为 `1..65535`。参数写作 `名称=值`，值为 token 或带引号字符串，`ma` 只能出现一次且须为十进制秒数，`persist` 仅能为 `1`。不允许空成员或将 `clear` 与其他行合并。按 [RFC 9110 §5.6.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.4) 的建议，生成时只允许转义双引号和反斜杠；接收时仍解码合法的 quoted-pair，如 `ma="6\0"` 表示 60 秒（[RFC 7838 §§3–4](https://www.rfc-editor.org/rfc/rfc7838.html#section-3)）。

| 符号 | 语义 |
| --- | --- |
| `http_alt_svc_default_max_age` | RFC 7838 §3.1 缺省新鲜期：86400 秒（24 小时）。 |
| `http_alt_svc_entry` | 单条已解析替代服务：`protocol_id_` 保留大小写敏感的线上 ALPN token。解码后须为 1…255 字节；仅 `%` 和非 token 字节必须且只能用大写 `%XX` 编码（RFC 7838 §3、RFC 7301 §3.1）。`host_` 为 RFC 3986 `uri-host`（保留 IPv6 方括号，空字符串表示沿用源站 host）；`port_` 为显式非零端口（`1..65535`）；`max_age_` 为 `ma` 参数秒数（缺省 86400，溢出饱和，允许 `0`）；`persist_` 仅在 `persist=1`（token 或 quoted-string `"1"`）时为 `true`，其余值按 RFC 7838 §3.1 忽略。 |
| `http_alt_svc_list` | `present_` 标识是否出现至少一条 `Alt-Svc` 字段；`clear_` 标识是否出现大小写敏感的 `"clear"`（使所有替代服务失效并清空 `entries_`，含同一响应中的其他条目）；`entries_` 按服务端优先级（线序）保存全部合法条目，畸形单项或含非法/重复 `ma` 的条目跳过，未知参数忽略。 |
| `parse_http_alt_svc(field_value)` | 解析单条 `Alt-Svc` 字段值（`present_` 恒为 `true`）；仅分配失败抛 `std::bad_alloc`。两种解析入口都容忍 `=` 两侧的空格或水平制表符，并忽略连续分号或末尾分号产生的空参数；`ma=` 等缺值参数仍使该条目无效。生成时 `=` 两侧不得留白，每个分号后必须有参数，如 `h3=":443"; ma=60`。 |
| `parse_http_alt_svc(headers)` | 按线序合并 `Alt-Svc` 字段行（无该字段时 `present_ == false` 且零分配）。跨行引号内的逗号和 `clear` 都是参数数据；只有独立的 `clear` 成员才立即清空 `entries_` 并置 `clear_ = true`。 |

## 9. 缓存、条件请求、范围、Cookie、CORS 与内容协商

### 9.1 [`"ruvia/http_cache.h"`](../ruvia-http/include/ruvia/http_cache.h)
<a id="api-http-cache-h"></a>

RFC 9111 / RFC 9213 缓存相关字段的解析与改写原语：`Cache-Control` 指令、定向缓存头（如 `CDN-Cache-Control`）、共享缓存的字段级 `private` / `no-cache` 剥离、客户端 `max-age` 重写、`Vary` 规格与缓存键、`Age` 计算以及 `304 Not Modified` 首部清洗与合并。本头只报告线路上的指令，新鲜度计算与复用策略由调用方负责。

#### 9.1.1 `enum class cache_control_directive`

每个枚举值是单一位掩码，供 `cache_control::has()` 查询。

| 成员 | 值 | 含义 |
| --- | --- | --- |
| `no_store` | `1U << 0` | 出现 `no-store`（RFC 9111 §5.2.1.5 / §5.2.2.5）；普通字段即使误带参数也保守地置位 |
| `no_cache` | `1U << 1` | 出现 `no-cache`，无论无参数还是带字段列表（RFC 9111 §5.2.1.4 / §5.2.2.4） |
| `no_transform` | `1U << 2` | 出现无参数 `no-transform`（§5.2.1.6 / §5.2.2.6） |
| `must_revalidate` | `1U << 3` | 出现无参数 `must-revalidate`（§5.2.2.2） |
| `proxy_revalidate` | `1U << 4` | 出现无参数 `proxy-revalidate`（§5.2.2.8） |
| `private_` | `1U << 5` | 出现 `private`，无论无参数还是带字段列表（§5.2.2.7） |
| `public_` | `1U << 6` | 出现无参数 `public`（§5.2.2.9） |
| `immutable` | `1U << 7` | 出现 `immutable`，忽略合法参数（RFC 8246 §2） |
| `only_if_cached` | `1U << 8` | 出现无参数 `only-if-cached`（§5.2.1.7） |
| `max_stale_any` | `1U << 9` | 出现不带参数的 `max-stale`，即接受任意陈旧程度（§5.2.1.2） |
| `private_unqualified` | `1U << 10` | `private` 为无限定形式（整个响应私有），或字段列表无法完整保存而保守降级为无限定 |
| `no_cache_unqualified` | `1U << 11` | `no-cache` 为无限定形式，或字段列表无法完整保存而保守降级为无限定 |
| `must_understand` | `1U << 12` | 出现 `must-understand`，要求缓存理解并遵守响应状态码的缓存要求（RFC 9111 §5.2.2.3） |

#### 9.1.2 `class cache_control`

已解析的指令集合（RFC 9111 §5.2）。可拷贝的值类型，默认构造为“无任何指令”；不分配内存，字段名列表保存在对象内联存储中。通常由 `parse_cache_control()`、`cache_control_field_parser::control()` / `take_control()` 或 `parse_targeted_cache_control()` 产生。

| 成员 | 语义 |
| --- | --- |
| `has(directive)` | `directive` 必须是恰好一位的掩码，否则返回 `false`；返回该位是否置位 |
| `no_store()` / `no_cache()` / `no_transform()` / `must_revalidate()` / `proxy_revalidate()` / `is_public()` / `immutable()` / `only_if_cached()` / `max_stale_any()` | 等价于 `has()` 对应枚举值 |
| `must_understand()` | 普通与定向缓存字段均报告此指令，不自动清除 `no_store()`。仅当缓存实现了该指令和相应状态码的缓存要求时，才应忽略同一响应的 `no-store` |
| `is_private()` | `private` 出现（任一形式） |
| `is_unqualified_private()` | `private` 为无限定形式（或降级为无限定） |
| `is_field_qualified_private()` | `is_private() && !is_unqualified_private()`，即仅有 `private="field, ..."` |
| `is_unqualified_no_cache()` / `is_field_qualified_no_cache()` | `no-cache` 的对应判定 |
| `max_age()` / `max_stale()` / `min_fresh()` / `s_maxage()` / `stale_while_revalidate()` / `stale_if_error()` | delta-seconds 指令的值；`std::nullopt` 表示指令缺失或其参数无效。`max_stale()` 在无参数 `max-stale` 时为空，此时 `max_stale_any()` 为真 |
| `private_field_count()` / `no_cache_field_count()` | 限定字段数量；对应指令为无限定形式时恒为 `0` |
| `private_field(index)` / `no_cache_field(index)` | 第 `index` 个限定字段名（已转为 ASCII 小写、去重）；越界或无限定形式时返回空视图。返回视图借用 `*this` 的内联存储，有效至该对象销毁或被赋值；右值重载 `= delete`，拒绝从临时 `cache_control` 取得悬空视图 |
| `has_private_field(name)` / `has_no_cache_field(name)` | ASCII 大小写不敏感地判断 `name` 是否被限定；无限定形式时返回 `false` |

字段级限定列表的容量：每个指令至多 16 个字段名、合计 256 字节、单名不超过 255 字节。列表语法无效、为空或超出容量时，该指令保守地降级为无限定形式（`*_unqualified` 置位、列表清空），因此调用方不会因截断而漏剥离字段。

#### 9.1.3 `class cache_control_field_parser` 与 `parse_cache_control`

`cache_control_field_parser` 把多行 `Cache-Control` 当作同一个逗号分隔指令列表增量解析（RFC 9110 §5.3）。默认构造即可使用；`update()` 每次吸收一行字段值，状态跨调用保留（`reset()` 重置）；`control()` 借用当前结果快照（右值重载删除），`take_control() &&` 移出结果并重置解析器。

解析规则（`parse_cache_control` 同样适用）：

- 指令名 ASCII 大小写不敏感；未知指令被忽略。无参数指令误带参数通常不生效；`no-store=1` 等仍按 `no-store` 处理，`immutable` 忽略合法的 token 或 quoted-string 参数。
- 先按线序合并同名字段再解释引号（RFC 9110 §§5.2、5.5）。跨行 quoted-string 内的逗号不会引入新指令，闭引号之后的指令仍生效。`private` / `no-cache` 的字段列表未闭合时暂按无限定处理；`no-transform` 判断和 `max-age` 改写使用相同的指令边界。
- delta-seconds 指令（`max-age`、`s-maxage`、`max-stale=N`、`min-fresh`、`stale-while-revalidate`、`stale-if-error`）以首次出现为准。即使首个参数无效（包括 `=` 两侧出现空白），结果也为 `std::nullopt`，同一行或后续行的重复指令不能覆盖它。参数可以是 DQUOTE 包裹的数字（quoted-pair 按 RFC 9110 §5.6.4 解码，`"6\0"` 等价于 `60`）；语法合法但溢出的值饱和为 `std::uint64_t` 最大值；空或含非数字字节的参数无效。
- `private` / `no-cache` 的无参数形式在任意位置出现都会覆盖限定形式并清空字段列表；限定形式的参数可以是 token 或 quoted-string，内容为字段名列表。

`parse_cache_control(value)` 解析单行或已用逗号连接的多行值；`parse_cache_control(headers)` 遍历首部块中所有名为 `Cache-Control`（大小写不敏感）的行。二者均不分配、不抛出。

#### 9.1.4 定向缓存控制（RFC 9213）

| 符号 | 语义 |
| --- | --- |
| `parse_targeted_cache_control(value)` | 将字段值按 RFC 9651 Structured Field Dictionary 解析为缓存响应指令（RFC 9213 §2.1）；忽略只适用于请求的 `only-if-cached`、`min-fresh` 和 `max-stale`，不影响有效非空字典的选择。字段为空、仅含空白、语法错误或超出[结构化字段上限](#api-http-priority-h)时返回 `std::nullopt`（整个字段无效）。键按 SF 规则区分大小写；同名成员后出现者覆盖先出现者。布尔指令取 SF 布尔值（`?0` 清除）；delta 指令只接受非负 Integer，否则视为缺失；`private` / `no-cache` 取 `?1`（无限定）或 String 类型的字段名列表（限定），不把 Token 当作 String。 |
| `parse_targeted_cache_control(headers, header_name)` | 按行序将同名字段作为一个 SF 字典解析，不分配拼接缓冲。`private` / `no-cache` 的字符串跨行时，行间逗号分隔字段名；列表不可用时整条指令按无限定处理，SF 语法错误仍使整个字典无效。`header_name` 为空时返回 `std::nullopt` |
| `resolve_targeted_cache_control(headers, target_headers)` | RFC 9213 §2.2：按 `target_headers` 顺序取第一个存在且有效、非空的定向字段。跳过空名以及标准字段 `Cache-Control`、`Expires`（大小写不敏感）。仅在没有可用的定向字段时才回退到标准 `Cache-Control` |
| `targeted_cache_control_selection::control_` | 选中的指令集合 |
| `targeted_cache_control_selection::selected_header_` | 选中的字段名：命中目标列表时借用 `target_headers` 中对应元素所指向的文本（调用方须保证其存活）；回退时为静态字面量 `"Cache-Control"`，块中没有 `Cache-Control` 时为空 |
| `targeted_cache_control_selection::targeted_` | 是否选中了定向字段（`Cache-Control` 选中或回退时为 `false`） |

#### 9.1.5 共享缓存字段剥离与 `no-transform`

| 函数 | 语义 |
| --- | --- |
| `strip_http_cache_private_headers` | RFC 9111 §5.2.2.7：`no-store`、无限定 `private` 或提名命中受保护名称时返回 `false`，整个首部块不变；否则删除全部被提名字段。CDN 可传入不可删除的表示元数据名称，不隐式假定宿主策略。 |
| `strip_http_cache_no_cache_headers` | RFC 9111 §5.2.2.4 的对应操作：`no-store` 或无限定 `no-cache` 时返回 `false`（未经验证不得复用）；否则删除 `no-cache="..."` 列出的字段并返回 `true` |
| `has_http_cache_no_transform` | 等价于 `parse_cache_control(...).no_transform()`，供代理与压缩路径判断是否允许变换表示（RFC 9110 §7.7） |

`editable_http_headers` 的绑定规则与单步原子性见 [`"ruvia/http_header_views.h"`](#api-http-header-views-h)；删除操作不会失败，因此两个剥离函数为 `noexcept`。

#### 9.1.6 客户端 `max-age` 重写

- **浏览器 TTL**：有值时替换 `max-age`，`nullopt` 时移除，不改变其他指令的含义。其余秒数去掉引号和转义，保留全部十进制数字，包括前导零和超出 `uint64_t` 范围的值。给 `private` 和 `no-cache` 的单字段参数补引号，去掉字段名中多余的反斜杠转义，以及 `immutable` 和 `no-store` 的冗余参数。跨行 `immutable` 参数必须是一个完整的引号字符串，闭合引号后夹杂其他文本时不启用该指令。
- **改写失败**：合并各行并规范化后，若保留的指令仍不符合响应发送语法（例如扩展参数的引号未闭合），改写函数抛出 `std::invalid_argument`，原 `Cache-Control` 和 `Expires` 均不变。
- **304 重验证**：比较 `Content-Encoding` 时跳过表示未编码的 `identity`，其余编码的顺序仍须一致。
- **响应改写**：合并全部 `Cache-Control` 行；移除 `private`、`no-cache` 字段名列表中的空项，列表畸形时按无限定指令处理。接收和改写时，`private`、`no-cache`、`no-store` 在 `=` 前有空格或制表符时仍按无限定指令生效，不据此放宽新鲜度限制。设置 TTL 时移除 `Expires`，只删除 `max-age` 时保留 `Expires`。写入失败保持原样。

#### 9.1.7 `class http_vary_spec` 与 `Vary` 缓存键

| 符号 | 语义 |
| --- | --- |
| `http_vary_spec` | 多行 `Vary` 的规范化规格（RFC 9111 §4.1）：字段名转为 ASCII 小写、去重，并按固定 ASCII 顺序排序。复制赋值分配失败时保留目标原有的完整规格 |
| `update(field_value)` | 吸收一行 `Vary` 值；忽略空成员，按 ASCII 大小写不敏感查重，仅新增名称才小写化并拥有存储。遇到 `*`、非法字段名或分配失败时清空名单并进入通配状态，直到 `reset()` 或移出名单。分配失败仍向调用方抛出异常；重试时须重新提供全部 `Vary` 行 |
| `update_headers(headers)` | 按顺序吸收块中每个 `Vary` 行。输入字段名和值可借用调用前的 `field_names()`，包括其中的子串；分配失败时与 `update` 一样进入通配状态并抛出异常 |
| `is_wildcard()` | 是否因 `*` 或无法确定完整的选择字段而禁止未经再验证的缓存复用；不会改写线上字段 |
| `empty()` | 既非通配也没有字段名 |
| `field_names()` / `take_field_names() &&` | 排序后的小写字段名；`field_names()` 借用 `*this` 至下一次 `update` / `update_headers` / `reset` 或对象销毁，右值重载 `= delete`；`take_field_names() &&` 移出列表并清空通配标记 |
| `parse_http_vary(...)` | 构造并 `update` / `update_headers` 一次的便捷函数 |
| `format_http_vary_cache_key(vary, request_headers)` | 通配时返回 `std::nullopt`；否则按 `field_names()` 顺序生成 `name:1:value`（存在）或 `name:0`（缺失），每行以 `\n` 结尾。去除值首尾 OWS，多行 `Cookie` 以 `"; "` 连接（RFC 9113 §8.2.3、RFC 9114 §4.2.1），其他多行字段以 `", "` 连接。`Accept`、`Accept-Charset`、`Accept-Encoding`、`Accept-Language` 把媒体类型、字符集、内容编码、语言范围和参数名按 ASCII 转为小写，并在引号外将逗号、分号统一为分隔符后一个空格。`Accept` 的 `charset` 值即使带引号也不区分大小写；媒体参数按解转义后的值匹配，可写成 token 的值不区分有无引号。`Accept-Encoding` 中 `x-gzip`、`x-compress` 分别等同 `gzip`、`compress`。四种协商字段按数值匹配合法权重，如 `q=0.50` 与 `q=0.5`；单个末尾 `q=1` 等同省略权重，但若它使 `Accept` 媒体范围超过 64 个非空参数，则保留该权重。重复权重、`q="1"`、`q=1.0000` 不按默认权重处理。保留其他参数值的大小写、引号内空白、分隔符和列表顺序。其余字段保留值内部的字节，不推断空白是否有语义（[RFC 9111 §4.1](https://www.rfc-editor.org/rfc/rfc9111.html#section-4.1)、[RFC 9110 §§8.4.1、12.4.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-12.4.2)） |
| `http_vary_requests_match(vary, a, b)` | 两个请求的缓存键均存在且相等时返回 `true`；通配时恒为 `false` |

若 `Vary` 选中的任一请求字段值含非法控制字符，或下述四个协商字段合并所有同名行后仍有未闭合的引号，则不生成缓存键（`std::nullopt`），即使与自身比较也返回 `false`。这同样适用于直接传入的字段视图，不要求先经线路解析。

四个协商字段在生成缓存键和匹配时均忽略引号外的空列表成员，包括同名字段中的空行；字段存在但列表为空仍不同于字段缺失（[RFC 9110 §5.6.1.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.1.2)、[RFC 9111 §4.1](https://www.rfc-editor.org/rfc/rfc9111.html#section-4.1)）。

`Accept-Charset` 的 token 和 `Accept` 的 `charset` 参数按 [IANA 注册字符集](https://www.iana.org/assignments/character-sets/) 合并同一字符集的别名，例如 `csUTF8` 与 `UTF-8`。仅本地协商支持的扩展拼写（如 `CP65001`）不与注册名共用缓存键。权重和成员顺序仍参与匹配。升级后使用别名的旧缓存键可能不再命中。

`Vary: Accept` 比较和生成缓存键时，只有明确写出 `text/plain` 的成员才对 `format`、`delsp` 的值忽略 ASCII 大小写（[RFC 3676 §4](https://www.rfc-editor.org/rfc/rfc3676.html#section-4)）。例如 `text/plain;format="Flowed"` 与 `text/plain;format=flowed` 等价，通配范围和其他媒体类型保留这两个参数值的大小写。

`Vary: Accept` 也按明确指定的媒体类型忽略以下参数值的 ASCII 大小写：`text/calendar` 的 `method`、`component`，`text/markdown` 的 `variant`，`application/atom+xml` 的 `type`，`message/external-body` 的 `access-type`、`permission`，以及 `multipart/related` 的 `type`、`multipart/signed` 和 `multipart/encrypted` 的 `protocol`、`multipart/report` 的 `report-type`。`boundary` 仍区分大小写。只有同一 `message/external-body` 范围唯一指定 `access-type=ftp`、`anon-ftp` 或 `tftp` 时，`site` 和 `mode` 才忽略 ASCII 大小写，参数顺序不限。升级时应清除旧的 `message/external-body` 缓存键。

`Vary: Accept` 与媒体协商按相同的十进制数值比较 `message/partial` 的正整数 `number`、`total` 和 `message/external-body` 的非负整数 `size`。缓存键去掉这些值的前导零，零保留一位；不改变 `id`、通配媒体范围或其他类型的同名参数。含前导零的旧键可能不再命中。

`Vary: Accept` 忽略引号外的空参数槽。单个 `q=1` 后还有媒体参数时，若能完整解析该成员且未超出参数上限，也省略默认权重。带引号的参数值跨越同名字段行时，连接行的 `, ` 属于参数值，仍须检查闭引号后的参数。例如 `text/plain;q=1;;profile=Blue` 与 `text/plain;profile=Blue` 共用缓存键；`text/plain;q=0.5;;profile=Blue` 则保留权重和 `profile` 约束（[RFC 9110 §5.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.2)、[§12.5.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-12.5.1)）。

带引号的 `q` 权重不是标准写法，上游可能采用不同的容错规则。因此 `q="0.5"` 和 `q="0\.5"` 在本地协商时等价，但不共用缓存键。

#### 9.1.8 `Age` 计算

- `http_cache_age_input`：RFC 9111 §4.2.3 的输入。`date_value_` 为响应 `Date`，`age_value_` 为响应 `Age`，`request_time_` / `response_time_` 为本地发出请求与收到响应的时刻，`now_` 为当前时刻（均为 Unix 秒）。
- **`parse_http_age`**：按 RFC 9111 §5.1 只解析首个逗号分隔成员。去除首尾 OWS 后，空值、引号形式或非数字返回 `std::nullopt`；溢出饱和为 `std::uint64_t` 最大值。
- **缓存日期**：计算年龄和比较 `304` 日期校验器时，日期不区分 ASCII 大小写，时区缩写只认 `GMT`（[RFC 9111 §4.2](https://www.rfc-editor.org/rfc/rfc9111.html#section-4.2)）。普通 `parse_http_date` 仍接受 `UT` 和 `UTC`。
- **`compute_http_cache_age`**：按 RFC 9111 §4.2.3 计算 `current_age`：`apparent_age = max(0, response_time - date_value)`（无 `Date` 时为 0），`corrected_age_value = age_value + (response_time - request_time)`，`corrected_initial_age = max(apparent_age, corrected_age_value)`，再加上 `resident_time = now - response_time`。负差值取 0，加法饱和。首部块重载遇到多行 `Date` 时直接返回 `UINT64_MAX`，按已过期处理；单行日期无效时按接收时间计算，带 `:60` 的日期比紧接着的 Unix 秒早一秒。只检查第一行 `Age`，即使该行的首个成员无效也不回退到后续行。

#### 9.1.9 `304 Not Modified` 首部

| 函数 | 语义 |
| --- | --- |
| `is_http_304_forbidden_header(name)` | 大小写不敏感地判断本库发送 `304` 时排除的字段：`Content-Type`、`Content-Length`、`Content-Range`、`Content-Encoding`、`Content-Language`、`Content-Disposition`、`Content-MD5`、`Content-Digest`、`Repr-Digest`、`Digest`、`Transfer-Encoding`、`Trailer`、`Forwarded`、`Early-Data`。该列表是本库发送策略，不是 RFC 对所有 `304` 的通用字段禁令。 |
| `sanitize_http_304_response_headers(headers)` | 删除上述全部字段；不会失败 |
| `merge_http_304_response_headers(cached, not_modified, rfc850_reference = std::nullopt)` | RFC 9111 §3.2、§4.3.4 刷新：按下一行的 `rfc850_reference` 解释两方的日期校验器。只采用名称与值合法、非逐跳、未被 `Connection` 提名（见 [`"ruvia/http_proxy_forwarding.h"`](#api-http-proxy-forwarding-h)）的字段。缓存合并继续保护上表中除 `Content-Language` 和 `Content-Disposition` 外的字段；这两项可更新语言、下载文件名等元数据而不改动正文。出现的字段名替换存储块的全部同名行；列表按 `304` 的原顺序写回，未出现的字段保留（`Age` 除外）。重复 `Expires` 只取首行（§4.2.1）；任一方重复 `Date`、`ETag` 或 `Last-Modified` 时匹配返回 `none`。除 `Age` 和 `Expires` 外，待合并的已知单值字段（如 `Server`、`Location`、`Content-Disposition`）重复时，所有存储目标均返回 `false`，原缓存不变。输入可整体或部分借用存储块。可能抛出 `std::bad_alloc`。 |
| `match_http_cache_validators(cached, validating, rfc850_reference = std::nullopt)` | 强校验器独立匹配：相同的强 ETag 或相同且双方均以 `Date` 证实为强的 `Last-Modified` 任一成立即为 `strong`，即使另一项变化；因此可采纳新增或变化的合法 ETag。非法或重复的 ETag 不参与回退。`304` 含强校验器时，弱匹配不足以刷新；否则新弱标签使用弱比较，无新标签时比较 `Last-Modified`（[RFC 9111 §4.3.4](https://www.rfc-editor.org/rfc/rfc9111.html#section-4.3.4)）。`rfc850_reference` 为解析 `Last-Modified` / `Date` 时传给 [`parse_http_date`](#api-http-date-h) 的 RFC 850 两位年份 50 年滚动窗口基准（默认 `std::nullopt` 拒绝 RFC 850 日期）；闰秒与下一秒不相等，库以 60 秒为时钟安全余量并计入闰秒（RFC 9110 §8.8.2.2）。显式 Content-Encoding 须按存储编码栈的顺序匹配；`x-gzip` / `gzip`、`x-compress` / `compress` 各自等价，缺省则保留存储编码。返回 `none` 表示不匹配，`unvalidated` 表示双方均无校验器。 |
| `weaken_http_cache_etag(headers)` | 编码转换后复用实体标签规则弱化 ETag；重复或非法标签拒绝且不修改，缺省或已经弱化成功。 |

- **刷新范围**：`304` 没有 `ETag`，且其 `Date` 缺失或不足以证明 `Last-Modified` 为强校验器时，即使存储项的日期为强，相同的修改时间也只返回 `weak`。调用方只能刷新匹配项中最近的一条（[RFC 9111 §4.3.4](https://www.rfc-editor.org/rfc/rfc9111.html#section-4.3.4)）。
- **304 准入**：任一方的 `Connection` 语法无效、超出预算，或将 `ETag`、`Last-Modified`、`Content-Encoding`、`Date`、`Age`、`Expires`、`Cache-Control`、`CDN-Cache-Control`、`Vary` 声明为逐跳字段时，`match_http_cache_validators` 返回 `none`，`merge_http_304_response_headers` 返回 `false` 且不修改缓存。其他逐跳字段不参与合并（[RFC 9110 §7.6.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.6.1)、[RFC 9111 §3.2](https://www.rfc-editor.org/rfc/rfc9111.html#section-3.2)）。
- **编码栈**：`304` 省略 `Content-Encoding` 时保留已存编码及顺序，包括语法合法的未知编码。已存编码列表语法错误时拒绝刷新，不改变缓存字段（[RFC 9110 §8.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-8.4)、[RFC 9111 §3.2](https://www.rfc-editor.org/rfc/rfc9111.html#section-3.2)）。
- **字段行错误**：`304` 中任一字段名非法或字段值含非法控制字符时，`merge_http_304_response_headers` 返回 `false`，原缓存不变。即使该行不参与合并，也不能丢弃它再选取后续同名行（[RFC 9110 §5.5](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.5)）。
- **重算年龄**：只采用验证响应首个 `Age` 列表成员（RFC 9111 §5.1）；没有首项或首项无效时清除旧 `Age`，避免用旧响应的年龄计算新一次验证（§4.2.3）。

### 9.2 [`"ruvia/http_representation.h"`](../ruvia-http/include/ruvia/http_representation.h)
<a id="api-http-representation-h"></a>

源站对“已选中、已存在的表示”求值条件请求（RFC 9110 §13）与 `Range` 的原语：方法资格表、条件首部提取、实体标签校验与强/弱比较、日期前提条件、`If-Range` 判定，以及把这些结果合成为唯一响应选择的 `plan_http_representation_response()`。不负责缓存未命中或表示选择。以 `const http_request&` 为参数的函数需要 [`"ruvia/http_request.h"`](#api-http-request-h)。

#### 9.2.1 方法资格与条件首部

`http_conditional_method_plan` 的四个字段（无默认初始化值，聚合初始化时必须给出）：

| 字段 | 含义 |
| --- | --- |
| `evaluates_preconditions_` | 该方法求值 `If-Match` / `If-None-Match` / `If-Unmodified-Since` |
| `uses_not_modified_response_` | `If-None-Match` 命中时回答 `304`（否则回答 `412`） |
| `evaluates_if_modified_since_` | 求值 `If-Modified-Since` |
| `evaluates_range_` | 求值 `Range` / `If-Range` |

`plan_http_conditional_method(method)` 的固定映射：

| `http_known_method` | 前提条件 | `304` | `If-Modified-Since` | `Range` |
| --- | --- | --- | --- | --- |
| `get` | 是 | 是 | 是 | 是 |
| `head` | 是 | 是 | 是 | 否 |
| `post` / `put` / `delete_` / `patch` | 是 | 否 | 否 | 否 |
| `options` / `connect` / `unknown` | 否 | 否 | 否 | 否 |

`get_http_conditional_headers(headers)` 返回借用首部来源的视图，有效期与输入首部存储相同；模板右值重载 `= delete`，拒绝从临时拥有型首部来源取视图。`If-Modified-Since` 或 `If-Unmodified-Since` 出现多行时视为无效日期条件（RFC 9110 §13.1.3、§13.1.4），对应视图为空，而不是把最后一行当作有效条件。`has_if_range_` 单独记录 `If-Range` 是否存在，因为空值的 `If-Range` 仍是存在的字段。

#### 9.2.2 实体标签前提条件

| 成员 | 语义 |
| --- | --- |
| `http_etag_field_condition` | 一个实体标签条件字段跨全部字段行累积的结果，等价于逗号连接后的整体列表，但不分配 |
| `present_` | 至少吸收过一行 |
| `valid_` | 整个列表语法有效。列表格式错误、`*` 与其他成员并存（包括跨行）、或 `*` 出现多次时为 `false`。调用方必须把“无效”与“未匹配”区别对待 |
| `matched_` | 某个成员与 `expected` 比较相等 |
| `wildcard_` | 出现 `*` |
| `update(value, expected, strong)` | 吸收一行；`strong` 为真时按强比较，否则按弱比较（RFC 9110 §8.8.3.2） |
| `matches()` | `valid_ && (wildcard_ \|\| matched_)` |
| `get_http_etag_preconditions(headers, etag)` | 用 `etag` 求值首部来源中的全部 `If-Match` 行（强比较，RFC 9110 §13.1.1）与全部 `If-None-Match` 行（弱比较，§13.1.2）。结果不借用输入首部 |

#### 9.2.3 日期前提条件与 `If-Range`

| 函数 | 语义 |
| --- | --- |
| `http_date_not_modified(value, modified, rfc850_reference = std::nullopt)` | `If-Modified-Since` 判定：`value` 为合法 HTTP-date（[`"ruvia/http_date.h"`](#api-http-date-h)，`rfc850_reference` 为可选 RFC 850 两位年份滑动窗口基准）且 `modified <= date` 时为 `true`；日期非法时为 `false`（条件被忽略，不回答 `304`） |
| `http_date_unmodified(value, modified, rfc850_reference = std::nullopt)` | `If-Unmodified-Since` 判定：日期非法（条件被忽略）或 `modified <= date` 时为 `true` |
| `http_if_range_allows(value, etag, modified, strong_date, rfc850_reference = std::nullopt)` | `If-Range` 是否仍授权范围响应（RFC 9110 §13.1.5）。空值返回 `false`。值以 `"` 或 `W/` 开头时按实体标签处理，只有与 `etag` 强比较相等才返回 `true`（弱标签永不匹配）。否则按日期处理（传入 `rfc850_reference`）：要求 `strong_date` 为真、`modified` 有值且与解析出的日期完全相等（不同于 `If-Modified-Since` 的 `<=`） |

条件日期保留闰秒的比较顺序，不把它视为紧接着的下一个 POSIX 秒。

#### 9.2.4 实体标签工具

单值实体标签（RFC 9110 §8.8.3）的校验、比较与弱化：

| 函数 | 语义 |
| --- | --- |
| `is_valid_http_entity_tag` | `[W/]"etagc*"`：可选的 `W/` 前缀（区分大小写）后为 DQUOTE 包围的 `etagc`（`%x21`、`%x23-7E` 或 obs-text）；不做 OWS 修剪 |
| `is_weak_http_entity_tag` / `is_strong_http_entity_tag` | 合法且带 / 不带 `W/` 前缀 |
| `http_strong_etag_equals` | 双方都是合法强标签且字节相等 |
| `http_weak_etag_equals` | 双方都合法，忽略 `W/` 前缀后 opaque-tag 相等 |
| `weaken_http_etag` | 先去除首尾 OWS；合法强标签返回加 `W/` 前缀的副本，其余输入（弱标签或非法值）原样返回修剪后的副本。可能抛出 `std::bad_alloc` |

#### 9.2.5 表示元数据与选项

`http_selected_representation_metadata` 描述已经选中的现有表示：

| 字段 | 默认值 | 含义 |
| --- | --- | --- |
| `length_` | `0` | 表示长度（[`http_content_length`](#api-http-content-length-h)，构造前检查 `0..UINT64_MAX`，负数抛出 `std::invalid_argument`） |
| `etag_` | 空 | 当前实体标签；`borrowed_text` 拒绝临时拥有型字符串（见 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)），仅在规划期间借用，计划不保留任何输入视图 |
| `last_modified_` | 空 | `Last-Modified` 对应的 Unix 秒；缺失时日期条件不被求值 |
| `strong_date_validator_` | `false` | 仅在 `last_modified_` 也存在时授权日期形式的 `If-Range`；普通日期前提条件不需要强验证器 |
| `content_coded_` | `false` | 表示带内容编码（`Content-Encoding`）。`multipart/byteranges` 的各部分无法声明整体表示的编码，首部级 `Content-Encoding` 又会声称 multipart 体本身被编码（RFC 9110 §8.4、§14.6），因此对此类表示的多范围请求回答完整表示（RFC 9110 §14.2 允许忽略 `Range`）；单范围仍是单部分 `206` |
| `last_modified_leap_second_` | `false` | `Last-Modified` 的秒为 `60` 时置真，`last_modified_` 存进位后的 Unix 秒。该闰秒晚于 `:59`、早于进位后的普通秒；`last_modified_` 缺失时忽略此标志 |

`enum class http_range_request_policy`（底层类型 `std::uint8_t`）：

| 成员 | 含义 |
| --- | --- |
| `ignore` | 不处理 `Range`，总是回答完整表示（默认） |
| `honor_byte_ranges` | 按字节范围回答 `206` / `416` |

`http_representation_response_options`：`normal_status_` 为求值前提条件与 `Range` 之前源站本应返回的状态（默认 `200`）；`range_policy_` 默认 `ignore`；`rfc850_date_reference_` 为求值 `If-Modified-Since`、`If-Unmodified-Since` 与日期型 `If-Range` 时传给 [`parse_http_date`](#api-http-date-h) 的可选 RFC 850 两位年份基准（默认 `std::nullopt` 拒绝 RFC 850 日期）。

#### 9.2.6 `class http_representation_response_plan` 与 `plan_http_representation_response`

互斥的源站响应选择，只拥有状态与切片值；响应体是否允许发送与线路分帧在提交写出时决定。对象只能由 `plan_http_representation_response()` 产生（无公开构造函数），可拷贝。

| 成员 | 语义 |
| --- | --- |
| `full()` | 回答完整表示，`status_` 为 `options.normal_status_` |
| `not_modified()` | 回答 `304 Not Modified` |
| `precondition_failed()` | 回答 `412 Precondition Failed` |
| `range_unsatisfiable()` | 回答 `416 Range Not Satisfiable`（调用方应附 `Content-Range: bytes */<length>`） |
| `partial()` | 单范围 `206`，值为已解析的 [`http_byte_range`](#api-http-range-h) |
| `multipart_ranges()` | 多范围 `206 multipart/byteranges`，值为 [`http_byte_range_set`](#api-http-range-h)（可直接交给 `make_http_multipart_byte_range_plan()`） |
| 上述访问器 | 恰好一个返回非空指针；指针借用计划对象；右值重载 `= delete`，拒绝从临时计划取悬空指针 |
| `status()` | 对应状态码：完整为 `full()->status_`，其余为 `304` / `412` / `416` / `206` |
| `authorized_by_if_range()` | 当 `partial()` 或 `multipart_ranges()` 回答的请求带有匹配的 `If-Range` 时为 `true`。RFC 9110 §15.3.7：此时 `206` 不应重复必需字段（`Date`、`Cache-Control`、`ETag`、`Expires`、`Content-Location`、`Vary`，以及 `Content-Range` 或 multipart `Content-Type`）以外的表示字段；没有 `If-Range` 时 `206` 必须携带 `200` 会携带的全部表示字段 |

`plan_http_representation_response()` 应在常规请求检查之后、执行方法之前调用，传入已选中的表示。`QUERY` 使用查询结果的元数据，不是目标 URI 本身的元数据；若缓存结果，缓存键必须包含查询内容和相关元数据（[RFC 10008 §2.7](https://www.rfc-editor.org/rfc/rfc10008.html#section-2.7)）。方法必须受支持且被允许；对其他扩展方法，调用方须确认其选择或修改该表示，非表示类扩展与重新定义条件语义的扩展不在本 API 范围内。所有日期比较都区分闰秒与下一秒，日期型 `If-Range` 必须精确匹配。求值顺序（RFC 9110 §13.2.2）：

1. `options.range_policy_` 不是已定义枚举值时抛出 `std::invalid_argument`。
2. 方法资格取自 `plan_http_conditional_method()`；`QUERY` 按等价资源的 `GET` 处理，调用方须先根据查询内容与元数据确定所选表示（[RFC 10008 §§2.2、2.6、2.8](https://www.rfc-editor.org/rfc/rfc10008.html#section-2.6)）。`CONNECT`、`OPTIONS`、`TRACE` 忽略条件，其他扩展方法按 `POST` 类处理。方法不求值前提条件，或 `normal_status_` 既非 `2xx` 也非 `412` 时，回答完整表示。
3. 存在 `If-Match` 时，`matches()` 为假（含列表无效）回答 `412`；否则在 `last_modified_` 存在且 `If-Unmodified-Since` 有效时，日期不满足回答 `412`。
4. 存在 `If-None-Match` 时，`matches()` 为真则 `GET` / `HEAD` / `QUERY` 回答 `304`、其他方法回答 `412`；不存在时，`GET` / `HEAD` / `QUERY` 在 `last_modified_` 存在且 `If-Modified-Since` 满足时回答 `304`。
5. 仅当 `normal_status_ == 200`、方法为 `GET` 或 `QUERY`、`range_policy_ == honor_byte_ranges` 且 `Range` 非空时继续：`If-Range` 存在但 `http_if_range_allows()` 为假回答完整表示；按默认 [`http_byte_range_options`](#api-http-range-h)（至多 16 个区间、`coalesce`）解析 `Range`；`ignored()` 回答完整表示；`unsatisfiable()` 回答 `416`；单区间回答 `partial()`；多区间且 `content_coded_` 为真回答完整表示，否则回答 `multipart_ranges()`。

可能抛出 `std::bad_alloc`（区间数超过内联容量时）。

### 9.3 [`"ruvia/http_range.h"`](../ruvia-http/include/ruvia/http_range.h)
<a id="api-http-range-h"></a>

字节范围（RFC 9110 §14）的解析与输出原语：`Range` 解析为有界区间集合（含区间上限与顺序策略）、`Content-Range` 解析、`206` 正文长度计算、流式单区间 / `multipart/byteranges` 切片器，以及适合 scatter-gather / 文件发送的拥有型 multipart 计划。无条件编译；公开依赖 [`"ruvia/http_content_length.h"`](#api-http-content-length-h) 与 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)（`RUVIA_LIFETIMEBOUND`）；multipart 边界与媒体类型的校验规则分别来自 [`"ruvia/http_multipart.h"`](#api-http-multipart-h) 的 `multipart_boundary` 与 [`"ruvia/http_content_negotiation.h"`](#api-http-content-negotiation-h) 的 `is_valid_http_content_type_field_value`。

#### 9.3.1 区间、选项与 `class http_byte_range_set`

- `http_byte_range`：已针对所选表示解析的区间，`offset_` 为首字节偏移，`length_` 为字节数（均默认 `0`）；`offset()` / `length()` 为同值访问器。
- `http_byte_range_options`：`max_ranges_` 默认 `16`，是保留区间数的上限；`order_policy_` 默认 `coalesce`。

`enum class http_byte_range_order_policy`：

| 成员 | 含义 |
| --- | --- |
| `coalesce` | 重叠或相邻的区间合并进其中最早出现的那个位置，其余区间保持请求顺序（结果不保证升序） |
| `strict_ascending_disjoint` | 保留每个请求区间（不合并）；任一区间的起点小于前一区间的末尾之后一字节（即回退或交叠；紧邻相接允许）时忽略整个 `Range` 字段 |

`http_byte_range_set`：有界结果。至多 16 个区间使用内联存储，不分配；`max_ranges_` 配置更大时溢出到堆。复制赋值分配失败时保留目标原有区间。移动构造与移动赋值均为 `noexcept`，使被移动源对象重置为空且忽略态（`ignored() == true`、`size() == 0`），自移动安全无操作。

| 成员 | 语义 |
| --- | --- |
| `capacity` | 内联容量 `16` |
| `ignored()` | `Range` 被忽略，应回答完整表示（默认构造对象即为此状态） |
| `unsatisfiable()` | 未被忽略但没有可满足区间，应回答 `416` |
| `ranges()` / `begin()` / `end()` | 区间视图与迭代器，借用 `*this`，在对象销毁或被赋值前有效；右值重载 `= delete` |
| `operator[](index)` | `index >= size()` 时抛出 `std::out_of_range`；右值重载 `= delete` |

`resolve_http_byte_range_set(field_value, length, options)` 的规则：

- `options.max_ranges_ == 0` 或 `options.order_policy_` 非合法枚举值属于非法本地配置，在解析前直接抛 `std::invalid_argument`。
- `Range` 的 `bytes` 不区分大小写。收发均允许 `=` 后和列表逗号两侧有空格或水平制表符，禁止在 `=` 前、`-` 两侧或数字内部插入空白（RFC 9110 §14.1.1，[勘误 7306](https://www.rfc-editor.org/errata/eid7306)）。例如 `bytes= 0-1, -2` 有效，`bytes=0-1, - 2` 整个字段被忽略。
- 结果为 `ignored()`：单位不是 `bytes`、缺少 `=` 或范围集为空；任一非空成员语法错误（缺少或多个 `-`、非数字、`first > last`）；空成员超过 32 个；仅含空成员；需要新增区间但已达到 `max_ranges_`；`strict_ascending_disjoint` 下出现非升序或交叠。已达上限时仍允许合并。
- 数值按饱和十进制解析。`first-last` 中 `last` 超出表示时截断到末字节；`first-` 取到末字节；`-suffix` 取末尾 `min(suffix, length)` 字节。`first >= length` 或 `-0` 的成员不可满足并被跳过。
- 未被忽略的范围集合没有可满足区间时，结果为 `unsatisfiable()`。
- **空表示**：非零后缀按 RFC 9110 §14.1.2 可满足，但无法生成字节区间；忽略 Range，发送完整空表示，而非 416。
- 可能抛出 `std::bad_alloc`（`max_ranges_ > 16` 时）。

#### 9.3.2 `Content-Range` 与正文长度

生成范围响应时，切片器和 multipart 计划原样写入非空的 `media_type`，因此要求它不含首尾空格或制表符。多区间长度计算也执行此检查。

| 符号 | 语义 |
| --- | --- |
| `http_content_range` | 已解析或受检构造的 `bytes first-last/total`（RFC 9110 §14.4），恒满足类不变量 `first() <= last() && last() < total()`。通过 `try_make(first, last, total)` 构造（不满足不变量时返回 `std::nullopt`）或由 `parse_http_content_range()` 返回。`first()` / `last()` / `total()` 返回原值；`offset()` 等于 `first()`；`length()` 为 `last() - first() + 1`；`range()` 为对应 `http_byte_range`；`operator==` 逐成员比较 |
| `parse_http_content_range(value)` | 接收时去除字段两端的 SP/HTAB。`bytes`（大小写不敏感）后必须恰有一个 SP，`-`、`/` 两侧和数字内部不允许空白；要求 `first <= last < total`。不支持未满足形式 `bytes */length` 与未知总长 `/*`，非法返回 `nullopt`。 |
| `compute_http_byte_range_content_length(ranges, length, media_type, boundary)` | 不分配、不生成正文，计算 `206` 正文字节数。区间为空、表示长度为 `0`、任一区间长度为 `0` 或越界时返回 `std::nullopt`；单区间返回其长度（忽略 `media_type` / `boundary`）。多区间要求合法 multipart 边界；`media_type` 可为空，否则必须为合法 `Content-Type` 值。长度计入各部分分隔行、存在的 `Content-Type`、`Content-Range` 与结尾边界；溢出返回 `std::nullopt` |
| 集合重载 | `ignored()` 或 `unsatisfiable()` 时返回 `std::nullopt`，否则转发到 span 重载 |

#### 9.3.3 `class http_byte_range_slicer`

流式字节范围切片器：接收按顺序到来的表示数据块（或从指定表示偏移开始的部分数据块），把属于所选区间的字节连同 multipart 分帧追加到调用方缓冲区。构造时复制区间、媒体类型与边界，此后不借用输入。

拷贝保留区间及切片进度；拷贝赋值失败时，目标仍可从原来的位置继续切片。

移动转移区间及切片进度。源对象不再报告完成，也不能继续 `write()` 或 `finish()`；重新赋值后才可复用，`reset()` 不恢复区间。

`write()` 的输入块可以借用输出缓冲区，所选字节包含字符串原末尾的 NUL 时也会原样追加。

| 成员 | 语义 |
| --- | --- |
| 构造函数 | 抛出 `std::invalid_argument`：区间为空（含集合 `ignored()`）、表示长度为 `0`、区间长度为 `0` 或越界、区间不是严格升序且不交叠、非空 `media_type` 不合法，或多区间的 `boundary` 不合法；多区间总长溢出 `uint64` 时抛出 `std::length_error`。`coalesce` 策略产生的集合可能不是升序，需改用 `strict_ascending_disjoint` 或下文的 multipart 计划 |
| `multipart()` | 区间数大于 1 |
| `content_length()` | 输出正文总字节数，与 `compute_http_byte_range_content_length()` 一致 |
| `content_type()` | 单区间为构造时的 `media_type`（可为空）；多区间为 `multipart/byteranges; boundary=<boundary>`，边界不是 token 时加引号。视图借用切片器；右值重载 `= delete` |
| `content_range()` | 单区间为 `bytes first-last/length`；多区间为空（各部分自带 `Content-Range`）。借用规则同上 |
| `current_offset()` | 已消费到的表示偏移 |
| `complete()` | 所有区间已输出完毕（多区间时包括结尾边界） |
| `write(chunk, output)` | 等价于 `write(current_offset(), chunk, output)` |
| `write(chunk_offset, chunk, output)` | `chunk_offset < current_offset()`、数据块越出表示、或 `chunk_offset` 跳过了尚未输出的区间字节时抛出 `std::invalid_argument`。数据块可以从当前偏移之后、下一个所需字节之前的任意位置开始。每个部分首次输出前追加 `--boundary\r\nContent-Type: ...\r\nContent-Range: bytes a-b/len\r\n\r\n`，部分结束追加 `\r\n`，最后追加 `--boundary--\r\n`。完成后再写入只推进 `current_offset()` |
| `finish()` | 只确认所有区间已经输出，未完成时抛出 `std::logic_error`；multipart 的结尾边界由 `write()` 输出 |
| `reset(start_offset)` | 回到第一个区间的起点，`current_offset()` 设为 `start_offset`，`complete()` 复位 |

- **输入别名**：`chunk` 可借用 `output` 的存储。多段输出先保全借用的字节，再追加分段首部和边界。
- **写入失败**：异常不会改变 `output` 已有内容或切片进度；可用原输入重试。

#### 9.3.4 `class http_multipart_byte_range_plan`

`multipart/byteranges` 的外层边界不能是嵌套边界的前缀。缓冲和流式切片会检查实际选中的字节，拒绝与分隔行前缀冲突的内容，包括跨输入块的匹配。仅计算长度或生成文件偏移计划时不会读取正文，调用方仍须选择不会与文件内容冲突的边界。

拥有复制的分帧元数据与有序文件切片描述的多范围计划，适合由传输层把元数据与文件区段以 scatter-gather 方式发送。仅可移动构造（拷贝与两种赋值均删除，显式复制用 `clone()`）。

`enum class http_multipart_byte_range_plan::segment_kind`：

| 成员 | 含义 |
| --- | --- |
| `metadata` | 线路片段来自 `metadata()` 中的 `[metadata_offset_, metadata_offset_ + metadata_length_)` |
| `file` | 线路片段是表示的 `[file_offset_, file_offset_ + file_length_)` 字节 |

| 成员 | 语义 |
| --- | --- |
| `segment` | 一个有序线路片段；未使用的偏移/长度字段为 `0` |
| `content_type()` | `multipart/byteranges; boundary=<boundary>`（非 token 边界加引号） |
| `metadata()` | 全部分帧文本拼接后的单一缓冲区 |
| `segments()` | 有序线路片段，不是 multipart 部分：相邻元数据可能合并为同一描述，消费者不得假定每个区间对应固定数量的片段 |
| 视图访问器 | 借用计划；右值重载 `= delete`；被移动后的对象返回空视图 |
| `content_length()` | 正文总字节数；被移动后的对象为 `0` |
| `clone()` | 深拷贝；被移动后的对象调用时抛出 `std::invalid_argument`；分配失败传播 `std::bad_alloc` |
| `make_http_multipart_byte_range_plan(...)` | 各段写出 `Content-Range`；仅当表示提供 `Content-Type` 时写入各段（RFC 9110 §15.3.7.2）。各段不携带 `Content-Encoding`；编码表示的多范围请求由 [9.2.5](#api-http-representation-h) 规划为完整响应。集合 `ignored()` / `unsatisfiable()`、区间数小于 2、表示长度为 `0`、非空 `media_type` 或 `boundary` 不合法、区间越界或长度为 `0` 均抛出 `std::invalid_argument`；大小溢出抛出 `std::length_error`。不要求区间升序 |

出站长度参数统一使用 [`http_content_length`](#api-http-content-length-h)：非负整数可直接传入，负数在构造时抛出 `std::invalid_argument`；已解析或已计算的长度仍以 `std::uint64_t` 返回。

### 9.4 [`"ruvia/http_cookie.h"`](../ruvia-http/include/ruvia/http_cookie.h)
<a id="api-http-cookie-h"></a>

Cookie 协议规则（[RFC 10025](https://www.rfc-editor.org/rfc/rfc10025.html)）：属性枚举与常量、`Cookie` 请求对写出、Cookie 值与名称前缀校验、`Cookie` 字段遍历、服务端 `Set-Cookie` 写出计划 `set_cookie_plan`，以及面向出站客户端的 `Set-Cookie` 借用解析 `parse_set_cookie()`。Web 层如何在响应上设置或删除 Cookie 见 [ruvia-web](ruvia-web.md)。

#### 9.4.1 枚举与常量

| 枚举 / 成员 | 含义 |
| --- | --- |
| `cookie_prefix::secure` | 名称写为 `__Secure-<name>`；要求 `Secure` |
| `cookie_prefix::host` | 名称写为 `__Host-<name>`；要求 `Secure`、`Path=/` 且无 `Domain` |
| `cookie_same_site::strict` / `lax` | 写出 `SameSite=Strict` / `SameSite=Lax` |
| `cookie_same_site::none` | 字面 `SameSite=None`；要求 `Secure` |
| `cookie_priority::low` / `medium` / `high` | 写出 `Priority=Low` / `Medium` / `High` |
| `cookie_attribute_policy::omit` | 不写出该布尔属性 |
| `cookie_attribute_policy::emit` | 写出该布尔属性 |
| `http_set_cookie_attribute::secure` | `1U << 0`：解析到 `Secure` |
| `http_set_cookie_attribute::partitioned` | `1U << 1`：解析到 `Partitioned` |
| `http_set_cookie_attribute::http_only` | `1U << 2`：解析到 `HttpOnly` |
| `http_set_cookie_attribute::path` | `1U << 3`：解析到 `Path`，包括显式选用默认路径的情形 |

- `cookie_deletion_expires`：删除 Cookie 用的 `Expires` 值（`Thu, 01 Jan 1970 00:00:00 GMT`，即 `system_clock` 纪元）。RFC 10025 §4.1.1 要求 `max-age-av` 首位非零，因此删除采用过去的 `Expires` 而非 `Max-Age=0`。
- `max_cookie_age_seconds`：接收侧（`parse_set_cookie()` 与 [`http_cookie_jar`](#api-http-cookie-jar-h)）采用 RFC 10025 §5.5 建议的 400 天寿命上限；`Set-Cookie` 写出方不强制。

#### 9.4.2 `Cookie` 请求对

| 函数 | 语义 |
| --- | --- |
| `cookie_request_pair_size(name, value)` | 名称非空时写出 `name=value`，空名时只写 `value`，不加 `=`。返回写出的字节数（RFC 10025 §5.8.3） |
| `write_cookie_request_pair(out, name, value)` | 在 `out` 开头受界写入恰好 `cookie_request_pair_size()` 字节并返回该写入切片（借用 `out`）。缓冲区过小时在写入前抛 `std::invalid_argument`。不校验内容。允许输入与输出重叠；仅当两个输入会相互覆盖时暂存较短者，分配失败抛 `std::bad_alloc` 且输出未被修改 |
| `append_cookie_request_pair(header_value, name, value)` | 向字符串类容器追加一个对，已有内容时先追加 `"; "` 分隔符。名称和值均为空时不追加。`name` / `value` 可以借用 `header_value` 自身（包括其结尾 NUL）。长度不可表示时抛出 `std::length_error`；任何失败都恢复原内容（容量可能已增长）。扩容可能重新分配，使先前取得的 `header_value` 视图失效，重试时须重新获取 |

#### 9.4.3 校验、前缀与 `Cookie` 字段遍历

| 函数 | 语义 |
| --- | --- |
| `is_valid_cookie_value` | RFC 10025 §4.1.1 `cookie-value`：`*cookie-octet`，或一对 DQUOTE 包围的 `*cookie-octet`（引号属于值本身）。`cookie-octet` 排除控制字符、SP、`"`、`,`、`;`、`\` 与 `0x7F` 及以上字节；空值合法 |
| `cookie_name_prefix(name)` | 线路名称以 `__Host-` 或 `__Secure-` 开头时（按 RFC 10025 §5.4 的用户代理规则，ASCII 大小写不敏感）返回对应前缀，否则 `std::nullopt` |
| `cookie_prefix_requirements_met(prefix, secure, path, domain)` | RFC 10025 §4.1.3：`secure` 前缀要求 `secure`；`host` 前缀还要求 `path == "/"` 且 `domain` 为空。`path` 为 `Path` 属性值，缺失时传空 |
| `http_cookie_prefix_text(prefix)` | 返回静态字面量 `"__Secure-"` 或 `"__Host-"`；未定义枚举值返回空 |
| `http_visit_cookie_pairs(value, visitor)` | 单遍识别 `;` 分段和段内第一个 `=`；引号无特殊含义，不含 `=` 的段跳过。名称与值去除首尾 OWS；`visitor(name, value)` 返回 `false` 时停止。视图借用 `value` |

#### 9.4.4 `struct cookie_options`

| 字段 | 默认值 | 含义 |
| --- | --- | --- |
| `path_` | `"/"` | `Path` 属性；为空时不写出。`borrowed_text` 保持零拷贝但拒绝临时拥有型字符串，避免存储的选项值内含已悬空的视图；属性由 `set_cookie_plan` 借用至序列化完成 |
| `domain_` | 空 | `Domain` 属性；为空时不写出（host-only） |
| `same_site_` | 空 | `SameSite` 属性 |
| `priority_` | 空 | `Priority` 属性 |
| `expires_` | 空 | `Expires`：按 UTC 向下取整到秒，写出 IMF-fixdate（年份 1900–9999）；寿命上限属于用户代理 |
| `max_age_` | 空 | `Max-Age`：正值照写；`0` 表示立即过期，写为 `Expires=cookie_deletion_expires`（替代 `expires_`）且不写 `Max-Age`；负值在转为无符号计数前被拒绝 |
| `prefix_` | 空 | 类型化名称前缀，写在名称之前 |
| `http_only_` / `secure_` / `partitioned_` | `omit` | `HttpOnly` / `Secure` / `Partitioned` 布尔属性 |

#### 9.4.5 `class set_cookie_plan`

新生成的 `Set-Cookie`（包括直接设置的响应字段）不接受闰秒 `:60`。即使该时刻是合法的 HTTP 日期，接收端也会忽略这条 `Expires` 属性，而非按下一分钟处理（[RFC 10025 §5.1.1](https://www.rfc-editor.org/rfc/rfc10025.html#section-5.1.1)）。

在运行时分配输出缓冲区之前校验并固定 `Set-Cookie` 字段值的精确形状。计划借用 `name`、`value` 以及 `options` 的 `path_`、`domain_` 原文直至 `write()` 完成：`name`、`value` 及 `cookie_options` 内部的 `path_`、`domain_` 均通过 [`borrowed_text`](#api-borrowed-text-h) 在编译期拒绝临时拥有型字符串（`cookie_options` 聚合值本身可作为右值指定初始化传入，因其内部字段只借用更长命的源文本）。计划本身可拷贝（拷贝仍借用同一输入）。

构造函数先计算完整线路长度（防止超长视图进入语法扫描或使后续写入长度回绕；`std::size_t` 无法表示时抛出 `std::length_error`），再校验，失败抛出 `std::invalid_argument`：

- 名称不是 token，或值不满足 `is_valid_cookie_value()`；
- 前缀 + 名称 + 值超过 4096 字节（采用 RFC 10025 §5.6 的接收上限）；
- `path_` 含 `%x20-7E` 以外字节或 `;`、超过 1024 字节、或带首尾空白；`domain_` 非空且不是 LDH 域名（每标签不超过 63 字节、总长不超过 253）；
- `expires_`（或 `max_age_ == 0` 产生的删除日期）无法表示为 IMF-fixdate（RFC 9110 §5.6.7、RFC 5322 §3.3）；`max_age_` 为负；
- 枚举字段为未定义值；
- `SameSite=None` 或 `Partitioned` 未同时 `Secure`；
- 名称前缀约束未满足：类型化 `prefix_` 优先；未设置时对字面名称按大小写不敏感检测 `__Host-` / `__Secure-`，使写出的每个 Cookie 都能被用户代理实际存储。

| 成员 | 语义 |
| --- | --- |
| `size()` | 线路字节数，`write()` 恰好写入这么多字节 |
| `name()` | 不含类型化前缀的名称 |
| `wire_prefix()` | 类型化前缀文本（`"__Secure-"` / `"__Host-"`），无则为空 |
| `path()` / `domain()` | 借用的属性值 |
| `write(output)` | 向 `output` 开头受界写入 `size()` 字节并返回该切片（借用 `output`）；`output.size() < size()` 时在写入前抛 `std::invalid_argument`，`output` 不得与借用输入重叠。写出顺序固定：`<prefix><name>=<value>`，然后按需 `; Path=`、`; Domain=`、`; Max-Age=`、`; Expires=`、`; HttpOnly`、`; Secure`、`; SameSite=`、`; Priority=`、`; Partitioned` |

示例（字段均为字面量或左值，满足借用要求）：

```cpp
const ruvia::set_cookie_plan plan("session", "example", {
    .same_site_ = ruvia::cookie_same_site::lax,
    .max_age_ = std::chrono::seconds(3600),
    .http_only_ = ruvia::cookie_attribute_policy::emit,
});
std::string wire(plan.size(), '\0');
(void)plan.write(wire);
// session=example; Path=/; Max-Age=3600; HttpOnly; SameSite=Lax
```

#### 9.4.6 `class http_set_cookie_view` 与 `parse_set_cookie`

面向出站客户端运行时、按 [RFC 10025 §5.6](https://www.rfc-editor.org/rfc/rfc10025.html#section-5.6) 用户代理算法得到的借用型、零分配 `Set-Cookie` 视图。只能由 `parse_set_cookie()` 产生；所有视图借用传入的字段值，因此拒绝任何元素为 `char` 的右值临时拥有型连续容器（含 `std::string`、`std::vector<char>`、`std::array<char, N>`）的重载为 `= delete`。

分段时同一遍识别 `;`、段内首个 `=` 并校验控制字节；后续 `=` 保留在值内。

首段没有 `=` 时，名称为空，整段作为值；`=value` 也表示无名 Cookie。名称和值去除首尾 SP / HTAB 后都为空、合计超过 4096 字节，或字段任意位置含 HTAB 以外的控制字节（`0x00-0x08`、`0x0A-0x1F`、`0x7F`）时，`parse_set_cookie(value)` 返回 `std::nullopt`。属性名大小写不敏感。任何属性的值去除首尾空白后超过 1024 字节时，只忽略该属性，先前有效值及后续属性不受影响。

| 成员 | 语义 |
| --- | --- |
| `name()` / `value()` | cookie-pair 的名称与值 |
| `path()` | 最后一个未忽略的 `Path` 值；缺失、空值或不以 `/` 开头时返回空，表示由调用方使用 default-path。可用 `has(http_set_cookie_attribute::path)` 区分缺失和显式回退（RFC 10025 §5.6.4） |
| `domain()` | 最后一个未忽略的 `Domain` 值，去掉一个前导 `.`，保留原始大小写供借用。空 `Domain` 或 `Domain=.` 均覆盖此前的域并选择 host-only |
| `expires()` | 最后一个可解析的 `Expires`，按 RFC 10025 §5.1.1 cookie-date 算法（含其允许的后缀），两位年份映射 70–99 → 19xx、0–69 → 20xx，早于 1601 年无效；无效值被忽略。超出系统时钟表示范围的合法日期钳制到对应的最早或最晚时刻（§5.6.1）。该算法不放宽发送端 IMF-fixdate 语法 |
| `max_age_seconds()` | 最后一个有效的 `Max-Age`：十进制校验与转换单遍完成，非法值（空、非数字、`+` 号等）不覆盖此前有效值；正值封顶为 `max_cookie_age_seconds`，仅对完整数字应用饱和（正溢出为上限，负溢出为 `INT64_MIN`）；可能为零或负数，由存储方判定为立即过期 |
| `has(attribute)` | 单一位掩码查询，非单一位返回 `false` |
| `secure()` / `http_only()` / `partitioned()` | 分别等价于 `has(http_set_cookie_attribute::secure / http_only / partitioned)` |
| `same_site()` | 最后一个 `SameSite`：`Strict` / `Lax` / `None`（大小写不敏感）；其他值把结果重置为空 |
| `same_site_none()` | `same_site() == cookie_same_site::none` |

`Partitioned` 独立于 `Secure` 报告；来源策略（`Secure` 与方案、域匹配、前缀约束）由调用方负责，参见 [`http_cookie_jar`](#api-http-cookie-jar-h)。

#### 9.4.7 局部改写一行 `Set-Cookie`

原样转发无需解析，也不要调用 `rewrite()`。只有要改写的行才按 [RFC 10025 §5.6](https://www.rfc-editor.org/rfc/rfc10025.html#section-5.6) 宽松接收，再按 [§4.1.1](https://www.rfc-editor.org/rfc/rfc10025.html#section-4.1.1) 严格生成。`rewrite()` 不带参数时仅规范化，成功返回拥有内容的字段值（不含字段名）。把它作为**生成字段**原位替换，不要按字段名覆盖全部 `Set-Cookie`。

```cpp
if (const auto cookie = ruvia::parse_set_cookie(value)) {
    auto wire = cookie->rewrite({.path_ = "/shop", .secure_ = ruvia::cookie_attribute_policy::emit});
    if (wire) {
        headers.replace_at(index, "Set-Cookie", *wire);
    }
}
```

- 未指定的成员保留接收语义；指定 `""` 可清空值、移除 `Path` 或 `Domain`，`omit` 移除标志。`same_site_`、`expires_`、`max_age_` 的外层空值表示不变，内层空值表示移除，例如 `.max_age_ = std::optional<std::chrono::seconds>{}`。借用的原文及补丁文本须保持不变直到调用结束。
- 已知属性按接收算法取有效结果，不重复输出。缺失或回退到默认路径时不擅自加 `Path=/`；`Domain` 去掉一个前导点；保留引号、`HttpOnly`、`Secure`、`SameSite`、`Partitioned`。`Priority` 等扩展按原顺序保留在已知属性之后，不猜测其含义。
- 历史 `Expires` 日期转为 IMF-fixdate。正 `Max-Age` 保留原秒数，不套用接收端 400 天上限。收到的非正 `Max-Age` 优先于 `Expires`，按删除语义生成 `Expires=Thu, 01 Jan 1970 00:00:00 GMT`；显式设置 `max_age_` 时与 `cookie_options` 相同，零表示删除、负值非法。
- 重写保留原始 `Expires` 的整秒日期（1900–9999 年），不受 `expires()` 为本机时钟所做的钳制影响。正 `Max-Age` 超出 `int64_t` 时返回 `unrepresentable_lifetime`；扩展重复或不符合生成语法返回 `invalid_extension`；不满足 `set_cookie_plan` 的规则（如无名、前缀限制、日期早于 1900 年）返回 `invalid_cookie`；长度不可表示返回 `too_large`。不返回部分结果，分配失败仍抛 `std::bad_alloc`。调用方可选择保留原行、调整补丁或拒绝响应。

### 9.5 [`"ruvia/http_cookie_jar.h"`](../ruvia-http/include/ruvia/http_cookie_jar.h)
<a id="api-http-cookie-jar-h"></a>

固定源站的 Sans-I/O RFC 10025 客户端 Cookie 容器：吸收响应 `Set-Cookie`、按请求目标生成出站 `Cookie` 首部，执行域、路径、`Secure`、`SameSite=None`、`Partitioned` 与 `__Secure-` / `__Host-` 前缀校验，`Max-Age` / `Expires` 400 天封顶、过期淘汰与数量/字节预算。以源站构造需要 [`"ruvia/http_authority.h"`](#api-http-authority-h) 的 `http_origin_view`；解析规则来自 [`"ruvia/http_cookie.h"`](#api-http-cookie-h)。

#### 9.5.1 `struct http_cookie_jar_options`

| 字段 | 默认值 | 含义 |
| --- | --- | --- |
| `max_cookies_` | `256` | 可存储的 Cookie 条目总上限（含 `set_cookie` 配置项与接收项；`0` 在构造时抛 `std::invalid_argument`） |
| `max_cookie_bytes_` | `32 * 1024` | 全部条目名称、值、路径、域字节数之和的上限（`0` 在构造时抛 `std::invalid_argument`） |

#### 9.5.2 `class http_cookie_jar`

容器对视图参数复制存储，对右值 `std::string&&`（构造函数的 `host` 与 `set_cookie` 的 `name` / `value`）零复制接管；可拷贝、可移动，内部无同步，同一实例的并发调用需由调用方串行化。时间参数 `now` 由调用方显式传入（保持纯 Sans-I/O 无隐式系统时钟调用）。`request_target` 可为 origin-form 或 `http(s)` absolute-form。固定源站的 jar 只对方案和主机均匹配的绝对 URI 收发 Cookie；不匹配时拒绝写入，也不发送配置或接收的 Cookie。方案匹配是本容器的限制，Cookie 不按端口隔离（RFC 10025 §§5.7–5.8、8.5）。

| 成员 | 语义 |
| --- | --- |
| 构造函数 | 固定源站的方案与主机；IPv6 主机按地址值比较。匹配绝对目标和 Cookie 域时，URI 主机中的非保留字符与其百分号编码等价（[RFC 3986 §2.3](https://www.rfc-editor.org/rfc/rfc3986.html#section-2.3)），不解码 `Domain` 属性或路径。方案不是 `http` / `https`、主机非法、或 `options.max_cookies_ == 0` / `options.max_cookie_bytes_ == 0` 时抛出 `std::invalid_argument`。`http_origin_view` 重载取其 `scheme()` 与 `host()` |
| `set_cookie(name, value)` | 追加或同名覆盖一个应用配置的 Cookie：固定路径 `"/"`、空域（host-only）、非 `Secure`、永不过期。校验条件为 `is_valid_http_header_name(name) && is_valid_cookie_value(value)`（不受 `parse_set_cookie` 单条 4096 字节上限约束），每条计入 `max_cookie_bytes_` 的精确存储字节数为 **`name.size() + value.size() + 1`**（含固定 `path_ = "/"`，覆盖已有同名配置项时先扣减旧条目的字节与计数）；名称/值非法，或仅配置 Cookie 自身即超出 `max_cookies_`（默认 256）/ `max_cookie_bytes_`（默认 32768）时抛出 `std::invalid_argument` 且容器保持原状（对比 `apply_set_cookie` 超限时返回 `false` 不修改容器）；若配置项与已有接收项合计超出配额，则优先淘汰最久未访问的接收 Cookie 直至满足预算。配置 Cookie 不会被接收的同名 Cookie 替换，且总会发送（与 `include_received` 无关） |
| 复制赋值 | 同时替换源站、Cookie、过期时间和配额；分配失败时目标容器保持原状 |
| 移动构造与移动赋值 | 源站、条目、配额和过期调度一起转移。移出后原容器为空，`storage_bytes()` 为零；重新赋值后再用于收发 Cookie。自移动赋值保持原状 |
| `apply_set_cookie(target, value, now)` | 吸收一个 `Set-Cookie` 值。先淘汰已过期条目；再以 `parse_set_cookie()` 解析；以下情形拒绝并返回 `false`：解析失败、非 `https` 源站收到 `Secure`、`Domain` 与主机不域匹配、`SameSite=None` 或 `Partitioned` 缺少 `Secure`、名称前缀约束不满足、新增或替换后超出容量。返回 `true` 表示已存储、已替换或已按删除处理 |
| `apply_response_cookies(target, headers, now)` | 对首部块中每个 `Set-Cookie` 行（大小写不敏感）执行与 `apply_set_cookie` 相同的处理，被拒绝的行静默忽略；即使没有 `Set-Cookie` 也清除已过期的 Cookie |
| `format_cookie_header(target, include_received, now)` | 生成出站 `Cookie` 字段值（以 `"; "` 连接，无名项仅写值）；没有匹配时返回空字符串 |
| `visit_matching_cookies(target, include_received, now, fn)` | 淘汰到期条目，按发送顺序为每个匹配项同步调用一次 `fn(std::string_view name, std::string_view value)`，不留存回调。配置项始终参与匹配，接收项仅在 `include_received` 为真时参与；均要求 `cookie_path_matches(request_path_only(target), path)`。参与发送的接收项将最后访问时间更新为 `now`。回调期间不得修改容器；视图借用容器存储，在下一次修改前有效，可作为下一次调用的输入 |
| `size()` / `empty()` | 条目数（含配置 Cookie） |
| `storage_bytes()` | 全部条目名称、值、路径、域字节数之和 |
| `clear()` | 删除全部条目（含配置 Cookie） |
| `cookie_domain_matches(host, domain)` | `domain` 为空、或与 `host` 大小写不敏感相等时为真。IPv6 可带方括号，不同拼写按地址精确比较。仅 DNS 主机名（字母、数字、连字符标签）可在标签边界匹配后缀，尾点须双方一致。IP 字面量和其他 URI reg-name 不匹配后缀（RFC 10025 §5.1.3）。不内置公共后缀列表 |
| `cookie_path_matches(request_path, cookie_path)` | [RFC 10025 §5.1.4](https://www.rfc-editor.org/rfc/rfc10025.html#section-5.1.4)：两条路径完全相同（包括均为空）即匹配。否则，Cookie 路径必须是请求路径的前缀，且此前缀以 `/` 结尾或其后紧接 `/`。不做路径归一化 |
| `request_path_only(target)` | 由绝对 URI 提取路径；普通路径截去第一个 `?` 或 `#` 及之后的部分；视图借用 `target` 或静态字面量 |
| `default_cookie_path(target)` | RFC 10025 §5.1.4 default-path：路径为空、不以 `/` 开头或只有一个 `/` 时为 `"/"`，否则为最后一个 `/` 之前的部分（不含该 `/`）；视图借用 `target` 或静态字面量 |

`request_path_only()` 与 `default_cookie_path()` 在编译期拒绝临时拥有型字符串和字符初始化列表。

接收 Cookie 的存储规则：

- 路径取 `Set-Cookie` 的 `Path`，缺失或无效时取 `default_cookie_path(target)`。`__Host-` 要求 `Secure`、host-only、出现 `Path` 且最终路径是 `/`。无名 Cookie 的值以 `__Host-` 或 `__Secure-` 开头时拒收。前缀均按 ASCII 大小写不敏感比较。
- **过期**：`Max-Age` 优先于 `Expires`，两者均缺省则为会话 Cookie。有效 `Max-Age` 在解析时封顶为 `max_cookie_age_seconds`；`Expires` 最晚为 `now + 400 天`。期限计算保留时钟精度，超出可表示范围时饱和到时钟上界。期限已到（包括饱和后等于 `now`）或 `Max-Age <= 0` 时只删除同一标识，不占配额；没有对应条目也返回 `true`。
- **替换与删除**按名称、域、host-only 标志、路径和 `Partitioned` 标志匹配（[RFC 10025 §5.7](https://www.rfc-editor.org/rfc/rfc10025.html#section-5.7) 及分区扩展）。省略 `Domain` 与显式指定本机域名是两个独立条目。显式域名大小写不敏感，等价的 IPv6 拼写属于同一标识；按本次解析出的拼写长度计费，host-only 计零。
- **配额淘汰（RFC 10025 §§5.7–5.8）**：新增或替换接收项会刷新最后访问时间。配置项挤占配额时先淘汰最久未访问的接收项，时间相同则按创建时间、首次接收顺序淘汰，与路径长度无关。
- **发送顺序（RFC 10025 §5.8.3）**：路径更长者优先，同长度时按创建时间由早到晚排列；同一创建时间保持插入顺序。替换 Cookie 保留原创建时间。
- 接收容量：新增条目在条目数已达 `max_cookies_` 时被拒绝；新增或替换后字节总数超过 `max_cookie_bytes_` 时被拒绝。接收新 Cookie 不会挤掉未过期的条目；过期条目在吸收或生成首部时惰性淘汰。

### 9.6 [`"ruvia/http_cors.h"`](../ruvia-http/include/ruvia/http_cors.h)
<a id="api-http-cors-h"></a>

预先校验的 CORS 策略原语（Fetch 标准 CORS 协议）：按请求求值预检、改写代理响应的 `Access-Control-*` 首部、为服务端响应应用 CORS 首部，以及 `Vary` 令牌合并。`ruvia-web` 的宿主级 CORS 配置与 [`cors_middleware`](ruvia-web.md#web-cors-middleware) 复用该策略。以 `const http_request&` 为参数的成员需要 [`"ruvia/http_request.h"`](#api-http-request-h)。

#### 9.6.1 `struct http_cors_policy_options`

```cpp
ruvia::cors_origins origins;
origins.exact("https://app.example.com");
origins.suffix("https://*.partner.example:443");

ruvia::http_cors_policy policy({
    .allowed_origins_ = std::move(origins),
    .allowed_methods_ = {"GET", "POST"},
    .allowed_headers_ = ruvia::cors_request_headers::named({"Content-Type", "X-Token"}),
    .allow_credentials_ = true,
});
```

`cors_origins` 持有规则文本，`exact()`、`suffix()` 可连续追加。迁移时把精确源和尾缀列表中的每一项分别传给这两个操作，不再从字符串形状猜测规则类型。允许任意来源统一写 `ruvia::cors_origins{}.any()`；反射请求首部统一写 `ruvia::cors_request_headers::reflect()`，不用布尔开关或 `"*"`。

| 字段 | 默认值 | 含义 |
| --- | --- | --- |
| `allowed_origins_` | 空 | `cors_origins`：`exact()` 只匹配指定的 WHATWG 序列化源或 `"null"`；`suffix("example.com")` 匹配该主机及其子域，`suffix(".example.com")` / `suffix("*.example.com")` 只匹配子域，可限定 `http` / `https` 方案及端口；`any()` 允许任意合法 Origin（含 `"null"`），响应 `Access-Control-Allow-Origin: *` |
| `allowed_methods_` | 空 | 允许的预检方法 token；有 `"*"` 时允许任意具体方法，不再用同列表的具体方法生成固定授权首部 |
| `allowed_headers_` | 空 | `cors_request_headers::named({...})` 指定允许的请求首部名；`cors_request_headers::reflect()` 反射 `Access-Control-Request-Headers` |
| `expose_headers_` | 空 | 写入 `Access-Control-Expose-Headers` 的字段名 |
| `allow_credentials_` | `false` | 写出 `Access-Control-Allow-Credentials: true`；要求显式 Origin 列表、尾缀或动态源回调 |
| `max_age_` | 空 | 写出 `Access-Control-Max-Age` |

Fail-Closed 默认语义：
- **源授权**：没有动态回调且 `allowed_origins_` 为空时，构造 `http_cors_policy` 抛出 `std::invalid_argument`。在同一个 `cors_origins` 上混用 `any()` 和具体规则时，无论先后，追加操作直接抛出 `std::invalid_argument`。
- **方法与请求首部**：`allowed_methods_` 为空时允许任意具体方法；`allowed_headers_` 为空时不放行任何额外预检请求首部。`named()` 列表中的 `"*"` 是配置错误。预检请求中的方法或首部名也不能是字面值 `"*"`。

#### 9.6.2 `struct http_cors_preflight_input` 与 `class http_cors_preflight_result`

- `http_cors_preflight_input`：脱离 `http_request` 的预检输入；`method_` 默认 `"OPTIONS"`，其余为对应请求字段的值（多行 `Access-Control-Request-Headers` 由调用方以逗号连接）。`borrowed_text` 字段拒绝临时拥有型字符串。
- `http_cors_preflight_result`：默认构造为拒绝且无首部。`accepted()` 与显式 `operator bool` 报告是否接受；`headers()` 左值借用内部 [`http_header_block`](#api-http-header-h)（右值重载 `= delete`）；`take_headers() &&` 移出首部块，并把对象置为未接受。

#### 9.6.3 `class http_cors_policy`

策略独立拥有配置，可复制、移动。拷贝赋值时若分配失败，目标策略保持不变。`evaluate_preflight` 只判断策略，不知道资源有哪些可用方法；返回的固定方法和首部列表保留配置顺序和拼写。服务端要结合最终响应限制授权，请用 `http_cors_response_plan`。

双参数构造要求非空 `allow_origin`，拒绝与 `any()` 联用。允许仅用回调授权，也可与精确源或尾缀取交集：仅在输入为合法序列化源或 `"null"` 且通过已配置的静态限制时，同步调用回调，返回 `true` 才授权。回调只借用本次输入，异常原样传播；跨线程共享策略时回调也必须支持并发调用。静态与动态策略都不会为缺少 `Origin` 的请求授权。

构造时校验全部配置，通配方法不豁免同列表中其他条目的校验。以下情形抛出 `std::invalid_argument`：没有任何有效源规则；动态回调为空；`any()` 与凭据或动态回调联用；精确 Origin 不是 WHATWG 序列化源或 `"null"`；尾缀模式为空、方案不是 `http` / `https`、主机不是合法域名（IP 字面量、空端口、首尾为 `.` 均拒绝）；方法不是合法 token；请求首部名为 `"*"`；首部名或公开首部名不是合法字段名；`max_age_` 为负。

| 成员 | 语义 |
| --- | --- |
| `allow_any_origin()` / `allow_credentials()` / `reflect_request_headers()` | 归一化后的有效设置（含上节默认推导） |
| `allows_origin(origin)` | 先检查序列化源语法及静态限制，再检查动态回调（如有）。静态规则中精确源、尾缀、通配源任一匹配即可；精确源按序列化文本匹配；尾缀检查方案、端口、主机和标签边界，不匹配 IP 或 `"null"`。没有静态限制时由回调决定是否接受合法序列化源或 `"null"` |
| `allows_method(method)` | 合法且不为 `*` 的方法 token，且允许任意方法或在列表中（区分大小写，RFC 9110 §9.1） |
| `allows_request_header(name)` | 合法且不为 `*` 的字段名，且反射模式或在列表中（大小写不敏感） |
| `evaluate_preflight(input, max_requested_headers = max_http_header_fields)` | `method_` 必须精确为 `"OPTIONS"`、`origin_` 非空且被允许、`access_control_request_method_`（去除 OWS 后）非空且被允许；`access_control_request_headers_` 非空时每个名称都须被允许、列表语法完整合法（固定授权模式也一样）且元素总数不超过 `max_requested_headers`（默认 `max_http_header_fields` = 256；传 `0` **不抛异常**，而是按值拒绝任何携带 `Access-Control-Request-Headers` 元素的预检请求，未携带该请求头时仍可放行）。接受时按序生成：`Access-Control-Allow-Origin`（任意 Origin 为 `*`，否则回显 Origin）、`Access-Control-Allow-Credentials: true`（启用凭据时）、`Access-Control-Allow-Methods`（配置列表，未配置时为请求的方法）、`Access-Control-Allow-Headers`（反射模式为请求列表合并成的单一字段，否则为配置列表；为空时省略）、`Access-Control-Max-Age`（配置时）、预检 `Vary`。拒绝时返回默认结果（`accepted() == false`） |
| `evaluate_preflight(method, headers, max_requested_headers = max_http_header_fields)` / `evaluate_preflight(request, max_requested_headers = max_http_header_fields)` | 要求唯一的 `Origin` 与 `Access-Control-Request-Method`；传入完整请求时还拒绝 `OPTIONS *`。逐行单遍扫描 `Access-Control-Request-Headers`，不先拼接输入。所有行共享 `max_requested_headers` 名称数量上限（默认 `256`，含重复名称与空项；传 `0` 行为同上），拒绝 `*`、空行与非法列表；仅反射输出时构造合并文本。输入结构体重载复用同一主链。 |
| `rewrite_response_headers(origin, headers)` | 用于转发/代理的实际响应：在一个原子首部事务中删除全部受控 `Access-Control-*` 首部并合并 `Vary: Origin`。`origin` 非空且被允许时写入 `Access-Control-Allow-Origin`、按需 `Access-Control-Allow-Credentials` 与 `Access-Control-Expose-Headers`。允许 `origin` 借用待编辑的首部。返回是否授权。所有 `editable_http_headers` 目标均保证全部成功或保持原样 |

- **预检缓存维度**：`Origin`、`Access-Control-Request-Method`、`Access-Control-Request-Headers` 均计入 `Vary`；请求字段即使不反射，也会影响是否授权。

`evaluate_preflight`、`rewrite_response_headers` 和下述 `apply` 可能抛出 `std::bad_alloc`。

##### `class http_cors_response_plan`：先判定源，再接管服务端响应头

计划借用请求与策略，两者在计划使用期间须存活且保持不变，拒绝右值。双参数构造只对唯一有效的 `Origin` 求值一次；单参数构造表示拒绝授权。`apply` 每次都移除已有的六个受控字段并合并 `Vary`，再按策略写入获准的字段，返回是否授权。响应被替换时可再次应用，不会重复调用源回调。

- 实际请求（包括返回 405 等错误的请求）：授权时写入 `Access-Control-Allow-Origin`，按配置添加 `Access-Control-Allow-Credentials` 与 `Access-Control-Expose-Headers`。`Allow` 不会被提升为跨源授权。
- `OPTIONS` 总是合并三个预检 `Vary` 维度并校验请求首部列表（上限 `max_http_header_fields`，即 256）；携带 `Access-Control-Request-Method` 时按预检处理。该字段必须唯一且方法获准，响应必须为 2xx、目标不是 `*`。若有 `Allow`，按所有同名行组成的方法列表区分大小写匹配；列表为空或语法错误则拒绝（RFC 9110 §§5.2、10.2.1）。只向 `Access-Control-Allow-Methods` 写入本次请求的方法，按策略生成 `Access-Control-Allow-Headers` 和 `Access-Control-Max-Age`，不写 `Access-Control-Expose-Headers`。路由层若已知资源或方法不存在，应使用拒绝计划，不应凭自定义成功响应授权。

#### 9.6.4 自由函数

| 函数 | 语义 |
| --- | --- |
| `is_http_cors_controlled_response_header(name)` | 大小写不敏感地判断是否为策略控制的响应首部：`Access-Control-Allow-Origin`、`Access-Control-Allow-Credentials`、`Access-Control-Allow-Methods`、`Access-Control-Allow-Headers`、`Access-Control-Expose-Headers`、`Access-Control-Max-Age` |
| `merge_http_vary_tokens(headers, tokens)` | 裁剪 OWS、跳过空令牌；全为空时不修改。其他令牌必须是合法字段名（非法抛出 `std::invalid_argument`），缺失的令牌按大小写不敏感去重后追加。即使没有缺失令牌，也会按原顺序合并重复的 `Vary` 行。重写时不复制原列表中的空成员。显式传入 `*`，或合并多行时发现已有 `*`，只保留 `Vary: *`。写入失败可能抛出 `std::bad_alloc` |
| `merge_http_vary_token(headers, token)` | 单令牌形式 |

### 9.7 [`"ruvia/http_content_negotiation.h"`](../ruvia-http/include/ruvia/http_content_negotiation.h)
<a id="api-http-content-negotiation-h"></a>

主动内容协商（RFC 9110 §12）原语：媒体类型截取与 `Content-Type` 校验、`Accept` / `Accept-Charset` / `Accept-Language` 的增量匹配，以及 `Accept-Encoding` 质量快照、响应编码候选集、选择结果与 `Content-Encoding` 可接受性求值。无条件编译；公开依赖 [`"ruvia/http_content_coding.h"`](#api-http-content-coding-h)（`http_content_coding`）与 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)；以请求/响应为参数的函数需要 [`"ruvia/http_request.h"`](#api-http-request-h) / [`"ruvia/http_response.h"`](#api-http-response-h)。

#### 9.7.1 媒体类型

- `http_media_type_only(value)`：返回第一个 `;` 之前、去除 OWS 的媒体类型部分（不做小写化）。视图借用输入；参数为 `borrowed_text`，因此拥有型字符串临时量无法传入。
- `is_valid_http_content_type_field_value(value)`：校验单个 `Content-Type` 值（RFC 9110 §8.3）：`type/subtype` 均为 token（不允许通配）；允许空分号参数槽；非空参数必须是 `name=value`，`=` 两侧无空白，值为 token 或 quoted-string，最多 64 个。参数名不得重复，`text/calendar` 的 `component` 和 `optinfo` 除外（RFC 5545 §8.1）。
- 文本类型显式指定 `charset` 时，解码后的名称不能为空，也不能含空白、控制字符或非 ASCII 字节。该规则适用于 `Content-Type`、生成的 `Accept`、`Accept-Patch`、`Accept-Query` 及 multipart 分段；分段参数按编号拼接后判断。省略参数时仍按各子类型的规则处理（[RFC 6657 §3](https://www.rfc-editor.org/rfc/rfc6657.html#section-3)）。
- `text/calendar` 的 `method`、`component`、`optinfo` 去除引号并解析转义后，必须是非空的 ASCII 字母、数字或 `-` 序列。同样适用于本地生成的 `Accept`、`Accept-Patch` 和 `Accept-Query` 中明确指定的 `text/calendar`，不限制其他类型的同名参数。
- 本地生成 `text/plain` 的 `Content-Type`、`Accept`、`Accept-Patch` 或 `Accept-Query` 时，`Format` 只接受 `Fixed` 或 `Flowed`，`DelSp` 只接受 `Yes` 或 `No`，忽略 ASCII 大小写（[RFC 3676 §4](https://www.rfc-editor.org/rfc/rfc3676.html#section-4)）。生成文本类型的 `Content-Type`（含字节范围分段）时，仅 `text/plain; format=flowed` 可以带 `DelSp`。协商字段可在 `text/plain` 或允许通配的 `text/*` 上单独约束 `DelSp`，若同时指定 `Format` 则必须为 `Flowed`。接收与原样转发不受发送限制。
- `text/markdown` 没有默认字符集。生成 `Content-Type` 或解析 multipart 分段时须提供非空 `charset`，例如 `text/markdown; charset=utf-8`。`Accept`、`Accept-Patch` 和 `Accept-Query` 可省略它。可选的 `variant` 解码后须为非空可打印 ASCII 文本，协商时忽略 ASCII 大小写（[RFC 7763 §2](https://www.rfc-editor.org/rfc/rfc7763.html#section-2)）。
- `text/csv` 的 `header` 可省略。生成 `Content-Type`、`Accept`、`Accept-Patch`、`Accept-Query` 或解析 multipart 分段时，若提供该参数，解码后的值只能是 `present` 或 `absent`（[RFC 7111 §5.1](https://www.rfc-editor.org/rfc/rfc7111.html#section-5.1)）。
- `application/atom+xml` 的 `type` 可省略。生成 `Content-Type`、`Accept`、`Accept-Patch`、`Accept-Query` 或解析 multipart 分段时，若提供该参数，解码后的值只能是 `entry` 或 `feed`，忽略 ASCII 大小写（[RFC 5023 §12.1](https://www.rfc-editor.org/rfc/rfc5023.html#section-12.1)）。
- `Accept-Query` 不要求列出 multipart 参数，但会校验显式提供的 `boundary` 及对应子类型的 `type`、`protocol`、`micalg`、`report-type`。例如 `multipart/related;type=text/html` 和 `multipart/related;type="text/html"` 等价（[RFC 10008 §3](https://www.rfc-editor.org/rfc/rfc10008.html#section-3)）。
- `text/vcard` 固定使用 UTF-8。生成 `Content-Type`、`Accept`、`Accept-Patch`、`Accept-Query` 或解析 multipart 分段时，可省略 `charset`；若明确指定 `text/vcard` 并提供 `charset`，解码后的值必须是 `UTF-8`（忽略 ASCII 大小写），不得为空或指定其他字符集。此限制不适用于 `text/*`（[RFC 6350 §3.1](https://www.rfc-editor.org/rfc/rfc6350.html#section-3.1)）。
- `message/http` 和 `application/http` 的 `version`、`msgtype` 均可省略。若提供，`version` 为一位数字、句点、一位数字（如 `1.1`），`msgtype` 为 `request` 或 `response`。`Content-Type`、生成的 `Accept`、`Accept-Patch`、`Accept-Query` 和 multipart 分段均按解码后的值校验（[RFC 9112 §§10.1–10.2](https://www.rfc-editor.org/rfc/rfc9112.html#section-10.1)、[RFC 9110 §2.5](https://www.rfc-editor.org/rfc/rfc9110.html#section-2.5)）。
- `message/sip` 和 `message/sipfrag` 的 `version` 只写版本号，不带 `SIP/`，句点两侧各至少一位十进制数字。`Accept` 匹配时，候选表示省略 `version` 等同于 `2.0`，按字面比较，`02.0` 不等于 `2.0`（[RFC 3261 §§7.1、25.1、27.5](https://www.rfc-editor.org/rfc/rfc3261.html#section-27.5)、[RFC 3420 §5](https://www.rfc-editor.org/rfc/rfc3420.html#section-5)）。
- `message/global-headers` 禁止显式 `charset`，即使值为 `UTF-8`。此规则适用于 `Content-Type`、生成的 `Accept`、`Accept-Patch`、`Accept-Query` 及 multipart 分段中的该媒体类型（[RFC 6533 §6.3](https://www.rfc-editor.org/rfc/rfc6533.html#section-6.3)）。
- `message/partial` 的 `Content-Type` 须有非空 `id` 和从 1 开始的十进制 `number`。若提供 `total`，不得小于 `number`；发送最后一片时须由调用方提供 `total`。`message/external-body` 须有非空 `access-type`，可用 `size` 指定非负字节数（[RFC 2046 §§5.2.2–5.2.3](https://www.rfc-editor.org/rfc/rfc2046.html#section-5.2.2)）。
- 生成 `Accept`、`Accept-Patch`、`Accept-Query` 时可省略上述参数；显式指定的 `id`、`access-type` 不得为空，分片编号、总数、字节数和 `permission` 仍按各自规则校验。指定 `access-type` 后，按该访问方式校验同一成员中给出的 `mode` 和定位参数，不受参数顺序影响。例如可只声明 `access-type=ftp`，但不能声明 `mode=octet;access-type=ftp`。`Accept` 协商按十进制数值匹配计数参数，例如 `number=02` 匹配 `number=2`，但 `id=02` 不匹配 `id=2`。
- 所有 `multipart` 子类型的 `Content-Type` 必须带一个合法的 `boundary`。去引号并解转义后长度为 1–70 字节，字符集按 [RFC 2046 §5.1.1](https://www.rfc-editor.org/rfc/rfc2046.html#section-5.1.1)，不能以空格结尾。响应头写入时即检查，不限于 `206`；`Accept` 中的媒体范围不受此要求约束（[RFC 9110 §8.3.3](https://www.rfc-editor.org/rfc/rfc9110.html#section-8.3.3)）。
- 生成 `multipart/signed` 和 `multipart/encrypted` 的 `Content-Type` 时还须提供 `protocol="类型/子类型"`；前者另须 `micalg`，多个算法写成带引号的逗号列表。`Accept` 不要求列出这些参数；匹配这两种媒体类型时，`protocol` 忽略 ASCII 大小写，`boundary` 仍区分大小写（[RFC 1847 §2](https://www.rfc-editor.org/rfc/rfc1847.html#section-2)）。
- 生成 `multipart/related` 的 `Content-Type` 时，须用 `type` 指明根部分的媒体类型，例如 `multipart/related; boundary=B; type="text/html"`。`type` 不含媒体参数；`Accept` 可省略它（[RFC 2387 §3.1](https://www.rfc-editor.org/rfc/rfc2387.html#section-3.1)）。
- 生成 `multipart/report` 的 `Content-Type` 时，`report-type` 必须写第二部分的子类型，例如 `delivery-status`，不能写完整的 `message/delivery-status`。`Accept` 可省略它；匹配时子类型忽略 ASCII 大小写，`boundary` 仍区分大小写（[RFC 6522 §3](https://www.rfc-editor.org/rfc/rfc6522.html#section-3)）。
- 解析嵌套部分时，`multipart/related`、`multipart/signed`、`multipart/encrypted` 和 `multipart/report` 同样要求上述参数，支持 MIME 分段参数和引号内转义。
- **权重原语**：`parse_http_quality_value` 严格解析单项 qvalue（无首尾空白），返回千分制 `0..1000`，非法与合法零权重可区分。
- **媒体范围原语**：`http_media_range` 暴露借用的 `type_`、`subtype_`、`quality_`（默认 1000）与 `parameter_count_`；`parse_http_media_range` 直接支持 `*/*`、`type/*`，复用有界参数解析，无需修改输入来提取权重。
- **缺省字符集**：未声明 `charset` 的 `text/calendar`、`text/csv`、`text/vcard` 按 UTF-8 匹配（RFC 5545 §3.1.4、RFC 7111 §5.1、RFC 6350 §§3.1、10.1）。日历的 `method`（RFC 6047 §2.4）与 `component` 值按 ASCII 忽略大小写。Accept 中的每项参数约束都须匹配。

#### 9.7.2 `Accept` 匹配

本地生成 `Accept` 时，权重 `q` 必须放在对应媒体范围的最后。接收时允许 `q` 出现在其他参数之前，后续参数仍参与媒体类型匹配（[RFC 9110 §12.5.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-12.5.1)）。具体匹配优先于通配项，包括权重为零的排除项（[勘误 7138](https://www.rfc-editor.org/errata/eid7138)）。

仅在接收 `Accept` 并协商时，将单独的 `*` 视为 `*/*`，并容许 `/` 两侧的空格和水平制表符。参数和权重照常参与匹配，例如 `*/*, text / plain;q=0` 仍排除 `text/plain`。生成字段、`parse_http_media_range` 和本地候选仍要求 `/` 两侧无空白，完整通配写作 `*/*`。

接收协商时，权重和 `Accept` 媒体参数的等号两侧可有空格和水平制表符。例如 `text/plain; format = flowed; q = 0, */*` 只排除 `format=flowed` 的 `text/plain`。生成字段、解析单项媒体范围和校验本地候选时仍要求 `name=value`，等号两侧不留空白（[RFC 9110 §5.6.6](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.6)）。

接收端协商 `Accept`、`Accept-Encoding`、`Accept-Language` 和 `Accept-Charset` 时，允许省略小数点前的零（如 `q=.5`）、在第三位小数后补零（如 `q=0.125000`），也接受一对双引号包裹的数字。引号内按 [RFC 9110 §5.6.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.6.4) 解转义，如 `q="0\.5"` 等价于 `q="0.5"`；解码后不接受空白或逗号，不截断或舍入 `q=0.1251`。生成字段和单项语法校验仍要求无引号、小数点前有整数、小数最多三位（[RFC 9110 §12.4.2](https://www.rfc-editor.org/rfc/rfc9110.html#section-12.4.2)）。

| 成员 | 含义 |
| --- | --- |
| `http_accept_token_match_mode::exact` | 令牌按 ASCII 大小写不敏感完全匹配，或由 `*` 匹配 |
| `http_accept_token_match_mode::language_prefix` | 按 [RFC 4647 §2.1](https://www.rfc-editor.org/rfc/rfc4647.html#section-2.1) 和 [§3.3.1](https://www.rfc-editor.org/rfc/rfc4647.html#section-3.3.1) 做基本过滤：`*` 匹配任意标签，其他范围忽略 ASCII 大小写，匹配完整标签或以 `-` 为界的前缀（`en` 匹配 `en-US`，不匹配 `english`）。接收时忽略 `en_US` 等非法范围，生成时拒绝；请使用 `en-US`。 |
| `http_accept_token_match_mode::charset` | `Accept-Charset`：按 [IANA Character Sets](https://www.iana.org/assignments/character-sets/character-sets.xhtml) 的 MIBenum 匹配名称和别名。显式排除优先于 `*`，例如 `*, cp850;q=0` 排除 `IBM850`，不排除 `IBM852`。 |

`Accept` 的 `charset` 参数使用同一登记表。含冒号或括号的名称只能用于带引号的参数。另兼容 `ASCII`、`SJIS`、`Shift-JIS`、`CP1250` 至 `CP1258`、`CP65001`（UTF-8）及省略连字符的 UTF 名称（如 `UTF16LE`）。不混用不同字节序、`GB_2312-80` 与 `GB2312`、`Shift_JIS` 与 `Windows-31J` 等不同编码，也不执行转码。

`http_accept_match` 累积一个候选表示跨多行 `Accept*` 字段的匹配结果，等价于按线序用逗号和空格连接，不分配也不复制字段。`Accept` 的引号参数跨行时，连接符属于参数值，整个媒体范围解析完成后才计分（[RFC 9110 §§5.2、5.3](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.2)）。默认构造为“无匹配”。每个候选表示使用一个独立对象，每行调用一次 `update_*`，每次传入相同的 `offered` 文本；调用结束后不借用这两个输入。

- 更具体的匹配覆盖较不具体的匹配，包括 `q=0` 排除；同等具体度取最高质量，与字段顺序无关。
- `update_media_type(field, offered)`：`offered` 必须是合法媒体类型（不含通配），否则不更新。具体度依次为 `*/*` < `type/*` < `type/subtype`；同级时匹配的非 `q` 参数越多越具体。空参数槽不影响具体度与质量，非空参数即使位于 `q` 之后也约束候选类型。参数名大小写不敏感；`charset` 按 IANA 注册别名或 ASCII 大小写不敏感比较（支持合法的带引号别名）。其他参数值区分大小写，带引号值按解码后的字节比较。任一方的非空参数（含 `q`）超过 64 个时不匹配；非法 `q` 视为 `0`。
- **`text/plain`**：候选表示未声明 `charset` 时按 `US-ASCII` 匹配（[RFC 6657 §4](https://www.rfc-editor.org/rfc/rfc6657.html#section-4)）。`format` 和 `delsp` 忽略 ASCII 大小写；缺省或未知 `format` 按 `fixed`。在 `text/*` 候选中，仅 `text/plain;format=flowed` 能满足 `delsp` 约束，此时缺省或未知值按 `no`（[RFC 3676 §4](https://www.rfc-editor.org/rfc/rfc3676.html#section-4)）。未声明 `format` 时，`format=fixed` 只作回退，不计入匹配参数数目；同级同数时优先采用直接匹配的权重。例如 `Accept: text/plain;q=0.7, text/plain;format=fixed;q=0.4` 对 `text/plain` 和 `text/plain;format=fixed` 分别给出 `0.7` 和 `0.4`。
- **`message/external-body`**：`Accept` 匹配 `access-type`、`permission` 时忽略 ASCII 大小写，文件名 `name` 仍区分大小写。实际 `Content-Type`（含 multipart 部件）须提供非空 `access-type` 和对应的非空定位参数：`ftp`、`anon-ftp`、`tftp` 要求 `name` 和 `site`，`local-file` 要求 `name`，`mail-server` 要求 `server`，`url` 要求 `url`。前三种访问方式的 `site` 须为完整 DNS 主机名，可带末尾根点，不接受裸简称或 IP 地址；仅这三种访问方式的 `site` 和 `mode` 在 `Accept` 匹配时忽略 ASCII 大小写。`Accept` 和 `Accept-Patch` 可只指定访问方式（[RFC 2046 §5.2.3](https://www.rfc-editor.org/rfc/rfc2046.html#section-5.2.3)、[RFC 2017 §3](https://www.rfc-editor.org/rfc/rfc2017.html#section-3)）。
  - `mail-server` 的 `server` 解码后须为单个 `addr-spec`，如 `server="list@example.org"`，不接受显示名、尖括号或地址列表。生成 `Accept`、`Accept-Patch`、`Accept-Query` 时可省略 `server`，若同时指定访问方式和地址则执行相同校验（[RFC 2046 §5.2.3.5](https://www.rfc-editor.org/rfc/rfc2046.html#section-5.2.3.5)）。
  - `Content-Type` 中可选的 `permission` 只接受 `read` 或 `read-write`。`ftp` 和 `anon-ftp` 的可选 `mode` 只接受 `ASCII`、`EBCDIC`、`IMAGE` 或 `LOCAL` 后接一位以上十进制数字；`tftp` 则只接受 `NETASCII`、`OCTET` 或 `MAIL`。这些值均忽略 ASCII 大小写，其他访问方式不套用 FTP 的 `mode` 规则。
  - `access-type=URL` 时，`url` 须带方案名和冒号，不接受相对路径、`mailto:`、非法 URI 字节或不完整的百分号编码。生成时用空格将长地址拆为每段不超过 40 字符的 URL-word；接收时允许更长的段，按 MIME 续段顺序还原。`Accept` 匹配时忽略双方 URL-word 间的空格和制表符，保留逗号及 `%20` 等编码字节。调用方仍须确认方案可用于取回指定类型的内容（[RFC 2017 §§2–3.1](https://www.rfc-editor.org/rfc/rfc2017.html#section-3.1)）。
- `update_token(field, offered, mode)`：令牌字段只允许可选的 `q` 权重，未知或额外参数使该成员不可接受（质量 `0`）。`language_prefix` 模式取最长的匹配范围。
- `matched()`：存在具体度不小于通配且质量大于 0 的匹配。
- `quality()`：未匹配时为 `0`，否则为 HTTP qvalue 的千分制值（`1` 到 `1000`）。

#### 9.7.3 `Accept-Encoding` 质量

`Accept-Encoding` 协商（RFC 9110 §12.5.3）：请求表达的每种编码权重。所有质量值使用千分制，`-1` 表示未出现。

| 成员 | 语义 |
| --- | --- |
| `http_accepted_encoding_quality::explicit_quality_` | 显式列出该编码时的最高权重 |
| `http_accepted_encoding_quality::wildcard_quality_` | `*` 的最高权重 |
| `quoted_`（两种累加器） | 按接收顺序逐行 `update` 时保留引号状态。接收端忽略跨行引号内的编码和通配符，闭引号后的下一个列表成员正常参与协商；发送端不接受带引号的编码参数。 |
| `update(accept_encoding, coding)` | 吸收一行，为 `coding` 累积权重；同一编码重复出现取最高权重。`gzip` 与已弃用的 `x-gzip`、`compress` 与 `x-compress` 共享同一权重，名称大小写不敏感。成员若带 `q` 以外的参数或 `q` 非法，其权重为 `0` |
| `quality(is_identity)` | 显式权重优先于通配；对 `identity`，没有显式权重时默认 `1000`，除非 `*;q=0` 将其排除；对其他编码，没有显式权重时取正的通配权重，否则为 `0` |
| `accepts(is_identity)` | `quality(is_identity) > 0` |
| `http_accepts_encoding(value, coding)` | 单字段值判定；`value` 为空（显式空字段）时只接受 `identity` |
| `http_accepts_encoding(request, coding)` | 合并请求中全部 `Accept-Encoding` 行；字段缺失时接受任何编码。请求只在调用期间借用 |
| `http_response_coding_qualities` | 内置五种编码的质量快照。`field_present_`：至少吸收过一行；`has_non_empty_item_`：存在非空成员。缺失字段与显式空字段语义不同：缺失表示任何编码均可接受，空值只接受 identity（无编码）表示 |
| `http_response_coding_qualities::update(value)` | 吸收一行，置 `field_present_`，按 `parse_http_content_coding_token()`（[`"ruvia/http_content_coding.h"`](#api-http-content-coding-h)）映射已知编码，`*` 更新全部五种编码的通配权重 |
| `http_response_coding_qualities::accepts(coding)` | 该编码在快照中可接受：字段缺失时全部可接受；字段存在但无非空成员时只有 identity 可接受；否则按 `quality()` |

#### 9.7.4 响应编码候选与选择

`http_response_coding_candidates`：表示策略实际能产生或取得的编码集合。用类型化集合代替原始 q 值整数，避免调用方重复实现 `Accept-Encoding` 排序。没有公开构造函数，从三个工厂开始：`empty()`（空集）、`identity_only()`、`all()`（`identity`、`gzip`、`deflate`、`brotli`、`zstd`）；`include(coding)` 加入一种编码并返回 `*this` 以便链式调用；`contains(coding)` 查询成员。

`http_response_coding_selection`：所选编码与 identity 回退判定来自同一份 `Accept-Encoding` 快照，避免运行时选择一个编码后又观察到过期或解析不同的 identity 质量。快照不借用请求。只能由 `from_qualities()`、`select()` 或 `http_response_coding_selection_for()` 得到。

| 成员 | 语义 |
| --- | --- |
| `from_qualities(qualities)` | 在全部可产生编码（`all()`）中选择 |
| `from_qualities(qualities, candidates)` | 在给定候选中选择：客户端 q 值最高者胜出；同分时按服务端偏好 `br > zstd > gzip > deflate > identity` 决胜；`q=0` 或客户端不接受的编码被排除。字段缺失时内置非 identity 编码的分值为 `999`、identity 为 `1000`，因此无 `Accept-Encoding` 时选择 identity；显式空字段只有 identity 可选 |
| `select(candidates)` | 用同一快照对另一组候选（例如某个表示存储实际持有的预压缩文件）重新排序，不再解析请求字段 |
| `acceptable()` | 客户端是否接受至少一个候选；为 `false` 表示协商失败，Web 层在需要发送内容时据此回答 `406 Not Acceptable`（见 [ruvia-web](ruvia-web.md)） |
| `coding()` | 所选编码；`!acceptable()` 时仅以 `identity` 作占位 |
| `identity_accepted()` | `accepts(http_content_coding::identity)` |
| `accepts(coding)` | 该内置编码对客户端是否可接受，与服务端偏好无关；用于处理器或表示存储已自行编码的响应。字段缺失时全部可接受 |
| `accepts(token, request)` | 自定义（扩展）编码：已知 token 转到上一重载；未知 token 借用 `request` 求值（仅在调用期间借用，快照不为扩展 token 分配存储） |
| `http_response_coding_selection_for(request)` | 把请求的全部 `Accept-Encoding` 行（RFC 9110 §5.3 合并重复列表字段）折叠为一个质量快照，并在全部可产生编码中选择。这是 HTTP/1、HTTP/2 与子请求共用的唯一 `Accept-Encoding` 偏好来源 |

#### 9.7.5 响应 `Content-Encoding` 可接受性

| 成员 | 含义 |
| --- | --- |
| `absent` | 响应没有 `Content-Encoding` |
| `accepted` | 编码栈中的每个编码都可被客户端接受 |
| `not_acceptable` | 至少一个编码不被客户端接受 |
| `invalid` | 某个 `Content-Encoding` 行语法无效 |

`evaluate_http_response_content_coding(selection, response, request)` 一次性解析响应的全部 `Content-Encoding` 行：内置编码以 `selection.accepts()` 判定；有实际编码时忽略 `identity`，只有 `identity` 时才按未编码内容判断。扩展编码仅在 `request` 非空且请求含 `Accept-Encoding` 时，在一次 `Accept-Encoding` 遍历中统一求值（`compress` / `x-compress` 视为同一编码），否则视为可接受。语法无效优先报告为 `invalid`。不超过 8 种不同扩展编码时不分配；更多时使用临时存储，分配失败抛出 `std::bad_alloc`。

#### 9.7.6 请求侧内容协商辅助

三者均零分配、`noexcept`。`offers` 为空或没有可接受候选时返回 `std::nullopt`。否则按服务端偏好顺序择优，返回被选中候选的 `std::string_view`（借用对应候选的字符存储，从不借用 `request` 或 `offers` span 自身）：

| 函数 | 语义 |
| --- | --- |
| `negotiate_request_media_type(request, offers)` | 合并全部 `Accept` 行，选择质量最高的媒体类型，同分按候选顺序优先。无 `Accept` 时选择首个符合媒体类型语法的具体候选，不再直接返回首项。两种情况下均跳过通配范围、语法错误或超过 64 个参数的候选；无匹配返回 `std::nullopt`。 |
| `negotiate_request_encoding(request, offers)` | 合并请求的全部 `Accept-Encoding` 行并在 `offers` 中选择可接受且质量最高的编码（同分按候选顺序优先）。 |
| `negotiate_request_token(request, offers, mode)` | 按 `mode` 读取 `Accept-Language`（`language_prefix`）或 `Accept-Charset`（其余模式）并选择最佳候选；字段缺失时返回 `offers.front()`。 |

## 10. HTTP/1.x

本章覆盖 HTTP/1.0 与 HTTP/1.1 的 sans-I/O 状态机：解析、分帧、正文解码与首部写出。全部类型不做网络 I/O，不持有套接字；驱动（例如 [ruvia-web](ruvia-web.md) 的 HTTP/1 会话）负责读写字节、超时与连接池。

服务端处理流程：

1. [`http1_server_request_parser::parse()`](#api-http1-server-request-h) 增量解析请求头，得到 `http_request`、请求体分帧计划 `http1_request_body_plan` 与连接计划 `http1_request_connection_plan`。
2. 以 `body_plan().framing()` 构造 [`http1_body_decoder`](#api-http1-message-body-h)，逐步去除分帧与传输编码。
3. 响应：缓冲响应经 `commit_http1_final_response()` + `plan_http1_buffered_response_head()`，流式响应经 `plan_http1_response_stream()` + `prepare_http1_response_stream_head()` 得到 `http1_response_head_plan`，再由 `append_http1_response_head()` 写入 `http_response_head_buffer`（见 [`"ruvia/http1_server_response.h"`](#api-http1-server-response-h)）。

客户端处理流程：

1. [`prepare_http1_client_request()`](#api-http1-client-request-h) 把 `http_request_head_view` 写成请求头并给出内容计划；流式内容由 `http1_request_content_writer` 规划 chunk 分段。
2. `take_exchange_state()` 取出的交换状态构造 [`http1_client_response_parser`](#api-http1-client-response-h)，增量解析 `1xx` 与最终响应头，得到 `http1_client_response_plan`。
3. 以 `plan().framing()` 构造 `http1_body_decoder`（`obs_fold_ = accept`、`trailer_message_ = response`）解码响应正文。

所有分帧决定共用 [`"ruvia/http1_connection_plan.h"`](#api-http1-connection-plan-h) 的 `http1_message_framing`。单步结果类型、终态重放与借用规则的跨头总述见[通用契约](#2-通用契约)与 [`"ruvia/decode_step.h"`](#api-decode-step-h)。

### 10.1 [`"ruvia/http1_connection_plan.h"`](../ruvia-http/include/ruvia/http1_connection_plan.h)
<a id="api-http1-connection-plan-h"></a>

HTTP/1 分帧值与请求侧连接复用计划：请求解析、客户端响应解析、服务端响应头计划与正文解码器共用的唯一分帧决定。

#### 10.1.1 枚举

`http1_request_body_consumption`：运行时在尝试复用传输前是否已读完整个请求消息。这是协议生命周期事实，不是产品策略开关：RFC 9112 §9.3 禁止在请求内容未读完时复用连接。

| 成员 | 值 | 含义 |
|---|---|---|
| `complete` | 0 | 请求内容已完整消费（或本来没有内容），连接计划不变。 |
| `incomplete` | 1 | 仍有未读的请求内容；`apply_request_body_consumption()` 据此要求关闭。 |

`http1_close_policy`：一次 HTTP/1 交换完成后连接是否复用。客户端请求写出器与服务端响应规划器用同一值表达同一线上决定。

| 成员 | 值 | 含义 |
|---|---|---|
| `allow_reuse` | 0 | 连接保持可复用（可回到连接池或继续读下一请求）。 |
| `close_after_response` | 1 | 写出 `Connection: close` 并在本次响应后关闭。 |

`http1_framing_kind`：HTTP/1 消息如何界定内容（RFC 9112 §6.3）。

| 成员 | 值 | 含义 |
|---|---|---|
| `no_content` | 0 | 消息在首部结束，之后没有属于本消息的字节。 |
| `known_length` | 1 | `Content-Length` 界定内容，长度可以为 0。 |
| `chunked` | 2 | 最后一个传输编码为 `chunked`，零长度 chunk 与 Trailer 区段结束消息。 |
| `close_delimited` | 3 | 连接关闭结束内容。 |

#### 10.1.2 `class http1_message_framing`

每种分帧只携带自己的载荷：`known_length` 携带长度，`chunked` 与 `close_delimited` 携带分帧之前施加的传输编码。没有公开构造函数与默认构造，只能经四个静态工厂取得；值可复制。

| 成员 | 说明 |
|---|---|
| `no_content()` | 无内容分帧。 |
| `known_length(content_length)` | 定长分帧；`content_length` 可为 0（仍属有分帧的空内容，区别于 `no_content`）。 |
| `chunked(transfer_codings = {})` | 分块分帧；`transfer_codings` 按施加顺序列出位于最终 `chunked` 之前的传输编码（类型见 [`"ruvia/http_content_coding.h"`](#api-http-content-coding-h)）。 |
| `close_delimited(transfer_codings = {})` | 关闭定界；`transfer_codings` 为最终传输编码不是 `chunked` 时的完整编码列表。 |
| `content_length()` | 仅 `known_length` 时为声明长度，其余种类为 0。 |
| `transfer_codings()` | 仅 `chunked` / `close_delimited` 时可能非空。解码器先去除分帧，再按逆序去除这些编码。返回引用借用本对象（`RUVIA_LIFETIMEBOUND`，见 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)）；右值重载被删除，禁止从临时分帧值取出悬垂引用。 |
| `requires_consumption()` | 首部之后是否还有属于本消息的字节：`known_length` 且长度非 0、`chunked`（即使解码内容为空，也必须消费终止零 chunk）、`close_delimited` 为 `true`；`no_content` 与 `known_length(0)` 为 `false`。 |

#### 10.1.3 `class http1_request_connection_plan` 与自由函数

不可变的请求侧 HTTP/1 持久连接契约。解析确定版本与初始复用策略；之后的请求体消费策略只能把它收紧为关闭，不能放宽。

| 成员 | 说明 |
|---|---|
| `http11_close()` | HTTP/1.1、`close_after_response`、非隧道请求。解析器的默认值与失败值基础。 |
| `protocol_version()` | 请求版本（`http_protocol_version`，见 [`"ruvia/http_message.h"`](#api-http-message-h)），用于响应头序列化保留原版本。 |
| `require_close()` | 返回同版本、同请求方法、`close_after_response` 的新计划。 |
| `request_method()` | 成功解析的已知请求方法。扩展方法及未指定方法的独立计划为 `unknown`。 |
| `bind_request_method(method)` | 返回绑定方法的计划；已有绑定时保留原方法。解析请求头或以请求创建流式响应计划时自动绑定，包括分类为 `unknown` 的扩展方法。 |
| `matches_request_method(method)` | 仅未绑定的独立计划可匹配任意方法；已绑定计划须与传入分类相同。方法名区分大小写，例如 `head` 不能套用 `HEAD` 的无正文分帧（[RFC 9112 §§3.1、6.3](https://www.rfc-editor.org/rfc/rfc9112.html#section-3.1)）。 |
| `tunnel_request()` | 是否为 CONNECT 请求。`2xx` 最终响应把连接变为隧道；其他任何最终响应必须关闭连接，因为客户端可能已乐观地发送隧道字节（RFC 9110 §9.3.6），这些字节绝不能被解析为后续请求。 |
| `with_tunnel_request()` | 返回请求方法为 `connect` 的新计划，版本与复用策略不变。 |

自由函数：

| 函数 | 说明 |
|---|---|
| `plan_http1_request_connection(version, tokens, request_method)` | 按 RFC 9112 §9.3 计算持久性：HTTP/1.1 除非 `tokens.close_` 为真否则持久；HTTP/1.0 仅在 `tokens.keep_alive_ && !tokens.close_` 时持久。`version` 必须为 `http10` 或 `http11`。指定方法时，提交阶段即校验方法与响应状态；未指定时由最终正文计划提供方法。这是唯一能以 `allow_reuse` 构造计划的入口。 |
| `apply_request_body_consumption(plan, consumption)` | `complete` 时原样返回，`incomplete` 时返回 `plan.require_close()`。 |

### 10.2 [`"ruvia/http1_server_request.h"`](../ruvia-http/include/ruvia/http1_server_request.h)
<a id="api-http1-server-request-h"></a>

服务端 HTTP/1 请求头解析器、请求体分帧计划与明文非 HTTP 输入判定。

#### 10.2.1 `class http1_request_body_plan`

只由 HTTP/1 解析器产生、由运行时驱动消费的不可变分帧契约；调用方无法合成绕过线上校验的计划（无公开构造函数）。请求永远不会是 `close_delimited`（RFC 9112 §6.3）：分帧为 `no_content`、`known_length` 或 `chunked`。

| 成员 | 说明 |
|---|---|
| `framing()` | 请求体分帧（[`http1_message_framing`](#api-http1-connection-plan-h)），用于构造 `http1_body_decoder`。借用本计划；右值重载被删除。 |
| `consumption_if_unread()` | 运行时从未读取请求体时，响应须记录的消费状态：仅当 `framing().requires_consumption()` 时为 `incomplete`，否则 `complete`。 |
| `expectations()` | 请求的 `Expect` 解析结果（[`"ruvia/http_request_expectation.h"`](#api-http-request-expectation-h)）。HTTP/1.0 请求的 `100-continue` 已被忽略。 |
| `expectation_plan(unsupported_policy)` | 以 `requires_consumption()` 决定内容指示（`will_follow` / `no_content`），调用 `http_request_expectations::server_plan()` 得到服务端 Expect 处置计划。 |

#### 10.2.2 明文非 HTTP 输入判定

明文监听器可静默丢弃请求行失败（`invalid_request_line` 或 `unsupported_http_version`）表明对端根本不在说 HTTP 的输入（例如 HTTP 端口上的 TLS 记录、SSH banner）。规则：

- `error` 不是上述两种之一：返回 `false`（照常应答）。
- 跳过被忽略的前导空行后，若首行（尚无 CRLF 时为当前全部可用字节）含有一个以空白分隔、形如 HTTP 版本的词（任意大小写的 `"HTTP/"` 前缀，或 token `"/"` DIGITs `"."` DIGITs），则判定为 HTTP，返回 `false`，应由 `make_http_protocol_error(error)` 应答。分类时将 VT、FF 也视为分隔符；严格请求行解析仍拒绝这些分隔符并返回 `400`（RFC 9112 §2.2、§3；错误到状态的映射见 [`"ruvia/http_protocol.h"`](#api-http-protocol-h)）。
- 否则：首行已以 CRLF 结束，或首字节不能开始方法 token 时返回 `true`（丢弃）。
- 其他解析错误总是应答。

#### 10.2.3 `class http1_server_request_parser`

一次解析一个请求的 sans-I/O 请求头解析器。解析器拥有它派生的请求、请求体计划与连接计划；请求的描述符存储在同一请求头的多次 `parse()` 之间保留，并在 `reset()` 时保留小容量堆块复用、释放超大容量块。

结果类型：`parse()` 的单步结果是 [`decode_step`](#api-decode-step-h) 三态之一。

| 结果 | `consumed_bytes()` | 含义 |
|---|---|---|
| `decode_need_input` | 0 | 请求头尚不完整。 |
| `decode_complete` | 请求头精确字节数（含被忽略的前导空行，直到 CRLF CRLF） | 请求头已完整解析，之后的字节属于请求体或下一请求。 |
| `http1_server_request_parse_failure` | 0 | 请求头被拒绝；`error()` 为 `http_parse_error`（枚举与状态映射见 [`"ruvia/http_protocol.h"`](#api-http-protocol-h)）。 |

成员语义：

| 成员 | 说明 |
|---|---|
| 默认构造 | `noexcept`；采用默认 `strict_rfc3986` 目标策略，状态 `active`，请求为空，计划为默认值（`no_content` 分帧、`http11_close()`）。 |
| `http1_server_request_parser_options` / `http1_server_request_parser(options)` | 显式指定请求目标策略 `options.request_target_policy_`（默认 `strict_rfc3986`，`proxy_preserve_utf8` 允许路径/查询保留良构 UTF-8 字节，见 [`"ruvia/http_uri.h"`](#api-http-uri-h)）；传入非法枚举值时构造抛 `std::invalid_argument`。 |
| `parse(buffer)` | 在左值解析器上解析 `buffer` 开头的请求头。`need_input` 之后以“同一字节 + 新输入”再次调用：已分类的字节不会重扫（解析器内部保存扫描进度；更短的 buffer 丢弃不再覆盖的进度）。完成或拒绝即结束本次解析；非 `active` 状态下调用抛 `std::logic_error`，直到 `reset()`。分配失败以 `std::bad_alloc` 传出且不发布完成状态；释放资源后可用同一 buffer 重试，但部分元数据可能残留，不保证回滚。 |
| `parse(borrowed_text) && = delete` | 拒绝在临时解析器对象上调用，并经 `borrowed_text` 拒绝右值临时拥有型 `char` 连续容器：完成后的 `request()` 零拷贝借用 `buffer`，临时容器或临时解析器都会导致悬垂。 |
| `state()` | `active`：等待更多输入；`finished`：请求头已完成；`failed`：已拒绝。 |
| `reset()` | 开始下一请求：清空请求（若此前未被 `take_parsed_request() &&` 移走描述符存储，则保留小容量描述符堆缓冲复用，仅释放超大容量块），恢复默认计划与扫描进度，状态回到 `active`。 |
| `request()` / `body_plan()` / `connection_plan()` | 只读借用解析结果；右值重载被删除。未完成时请求为空。失败后清除借用的输入、保留已接受的版本并要求关闭连接；若请求行以 `HEAD` 和空格开始，还保留该方法，以便错误响应也在首部结束，不发送正文（[RFC 9112 §6.3](https://www.rfc-editor.org/rfc/rfc9112.html#section-6.3)）。 |
| `take_parsed_request() &&` | 以单次 `std::move(parser).take_parsed_request()` 移出包含 `request_`、`body_plan_`、`connection_plan_` 的移动唯一聚合 `http1_parsed_request`，并在原处留下默认值；左值重载 `= delete`。此后解析器只可 `reset()` 或析构；取走请求即移交其描述符存储。 |

借用：完成后 `request()`（以及 `take_parsed_request().request_`）的方法、目标、路径、查询与首部视图零拷贝借用传给 `parse()` 的 `buffer`；调用方须保持这些字节存活且不变，直到不再使用请求。描述符数组按实际字段数增长，不按首部字节上限预留。

线上规则（RFC 9112）：

- 前导空行：请求行之前的 CRLF 空行被忽略，计入 `max_http_header_bytes`；裸 LF 报告 `invalid_request_line`（§2.2）。
- 提前拒绝：首字节不能开始方法 token 时立即报告 `invalid_request_line`。裸 LF 或 CR 后紧跟非 LF 字节时，请求行立即报告 `invalid_request_line`，字段行立即报告 `invalid_header`（§2.2）。分包处只有 CR 时继续等待下一字节。
- 请求头和响应头都计入结尾空行。若剩余预算已不足以补齐 `CRLF CRLF`，解析器立即报告超限，不再请求更多输入；已收到的终止符前缀不重复计费。
- 首部上限：字节上限 `max_http_header_bytes`（64 KiB）与行数上限 `max_http_header_fields`（256）同时生效（见 [`"ruvia/http_field_section_budget.h"`](#api-http-field-section-budget-h)）。到达字节上限时，若合法方法 token 过长以致无法容纳最短请求行，报告 `method_too_long`（`501`）；方法中出现非法字节仍为 `invalid_request_line`（`400`）。目标过长以致无法容纳请求行末尾的空格、版本和 CRLF，报告 `uri_too_long`（`414`，[RFC 9112 §3](https://www.rfc-editor.org/rfc/rfc9112.html#section-3)）。其他首部超限或第 257 个字段行报告 `header_too_large`（`431`）。
- 版本：`HTTP/1.0` 为 `http10`；`HTTP/1.x`（x 为 1–9）按 HTTP/1.1 处理（RFC 9110 §6.2）；主版本不为 1 报告 `unsupported_http_version`；格式不符报告 `invalid_request_line`。
- `Host`：HTTP/1.1 缺少 `Host` 报告 `missing_host`；absolute-form 与 authority-form 请求中，`Host` 字段值绑定为请求目标的 authority（§3.2.2、§3.3），应用不会观察到第二个路由事实。
- obs-fold：请求首部中的折行（以 SP/HTAB 开头的续行）报告 `invalid_header`。
- 分帧：`Transfer-Encoding` 与 `Content-Length` 同时出现、最终编码不是 `chunked`、或 HTTP/1.0 请求携带 `Transfer-Encoding`（§6.1，视为分帧故障）均报告 `invalid_transfer_encoding`；不支持的传输编码报告 `unsupported_transfer_encoding`；`Content-Length` 超出 `std::size_t` 报告 `invalid_content_length`。CONNECT 请求携带任何 `Transfer-Encoding` 报告 `invalid_transfer_encoding`，非零 `Content-Length` 报告 `invalid_content_length`（RFC 9110 §9.3.6）；TRACE 正文分帧明确，照常分帧与消费。
- 连接：`plan_http1_request_connection()` 按版本与 `Connection` 的 `close` / `keep-alive` 计算复用，并在请求头解析成功后绑定请求方法。请求中的 `TE` 不决定分帧。`TE` 与 `Expect` 的引号参数可跨同名字段行，合并后仍未闭合则拒绝（[RFC 9110 §§5.2、5.6.4](https://www.rfc-editor.org/rfc/rfc9110.html#section-5.2)）。HTTP/1.0 请求的 `Upgrade` 只做通用字段值校验（RFC 9110 §7.8 要求忽略）。
- 失败：任何拒绝都使连接计划要求关闭（消息边界未知，RFC 9112 §6.1、§6.3）。

示例（服务端读取请求头与请求体；I/O 省略）：

```cpp
ruvia::http1_server_request_parser parser;
std::string input;  // 连接读缓冲；request() 借用其中的请求头字节
auto step = parser.parse(input);
if (step.holds<ruvia::decode_need_input>()) {
    // 追加读取后以同一 input 再次 parse()
} else if (const auto* failure = step.get_if<ruvia::http1_server_request_parse_failure>()) {
    if (!ruvia::should_drop_invalid_cleartext_http1_input(input, failure->error())) {
        const auto error = ruvia::make_http_protocol_error(failure->error());
        // 以 error.status() 应答，随后关闭连接
    }
} else {
    std::string_view rest = std::string_view(input).substr(step.consumed_bytes());
    ruvia::http1_body_decoder body(parser.body_plan().framing(),
                                   {.body_limit_ = ruvia::protocol_byte_limit::limited(1 << 20)});
    std::array<char, 16 * 1024> scratch;
    for (;;) {
        auto r = body.decode(rest, scratch);  // 具名左值 decoder；结果不拥有正文 / Trailer
        rest.remove_prefix(r.consumed_bytes());
        if (const auto* out = r.get_if<ruvia::decode_output>()) {
            // 消费 out->text() 或 out->bytes()
        } else if (r.holds<ruvia::decode_complete>() || r.holds<ruvia::decode_need_input>()) {
            break;  // need_input：保留 rest 并读取更多
        } else if (const auto* f = r.get_if<ruvia::http1_body_decode_failure>()) {
            throw ruvia::make_http_protocol_error(f->error());
        } else if (const auto* trailers = r.get_if<ruvia::http1_body_trailers>()) {
            // 在下一次 decode / finish_input / reset 前消费 trailers->fields()；
            // 若需继续持有字段，直接用 body.extract_trailers() 接管。
        }
    }
}
```

### 10.3 [`"ruvia/http1_message_body.h"`](../ruvia-http/include/ruvia/http1_message_body.h)
<a id="api-http1-message-body-h"></a>

服务端与客户端共用的唯一 HTTP/1 消息正文解码器：先去除分帧，再按逆序去除分帧携带的传输编码。

#### 10.3.1 错误与映射

| 成员 | 值 | 含义 | 请求侧映射（`make_http_protocol_error`） | 响应侧诊断（`http1_body_decode_error_message`） |
|---|---|---|---|---|
| `invalid_framing` | 0 | chunk 分帧或 Trailer 区段格式错误。 | `400`，code `invalid_chunked_body` | `invalid HTTP/1 response body framing` |
| `framing_limit_exceeded` | 1 | chunk-size 行、chunk-ext 或 Trailer 区段超过各自预算。 | `413`，code `chunked_framing_too_large` | `invalid HTTP/1 response body framing` |
| `body_limit_exceeded` | 2 | chunk 载荷或传输解码后内容超出 `http1_body_decoder_options::body_limit_`。 | `413`，code `request_body_too_large` | `HTTP/1 response body is too large` |
| `invalid_transfer_coding` | 3 | 编码字节损坏、编码结束后仍有字节、或完整的 chunked 分帧留下未完成的编码。 | `400`，code `invalid_transfer_coding_body` | `invalid HTTP/1 response transfer coding` |
| `incomplete_body` | 4 | 输入在分帧结束前结束（EOF）。 | `400`，code `incomplete_request_body` | `incomplete HTTP/1 response body` |

`make_http_protocol_error(http1_body_decode_error)` 给出服务端对请求体解码失败的应答状态，`http1_body_decode_error_message()` 给出客户端报告响应体失败的诊断文本（静态字符串）。`make_http_protocol_error` 是按各错误族枚举重载的单一名称：本头定义 `http1_body_decode_error` 重载，`http1_chunk_decode_error` 重载见 [`"ruvia/http1_chunked_body.h"`](#api-http1-chunked-body-h)，`http_parse_error` 重载见 [`"ruvia/http_protocol.h"`](#api-http-protocol-h)，`http_request_body_failure` 与 `(http_content_decode_error, http_coding_field)` 重载见 [`"ruvia/http_request_body_failure.h"`](#api-http-request-body-failure-h)，multipart 与 WebSocket 重载分别见 [`"ruvia/http_multipart.h"`](#api-http-multipart-h) 与 [`"ruvia/websocket_handshake_common.h"`](#api-websocket-handshake-common-h)。

#### 10.3.2 `class http1_body_trailers` 与结果类型

`http1_body_trailers` 是结束 chunked 正文的 Trailer 区段（可能为空），只由解码器构造。`fields()` 只读借用解码器拥有的字段块，仅在区段保留了字段时才分配：字段名小写，接受的 obs-fold 已替换为 SP（RFC 9112 §5.2），RFC 9110 §6.5.1 禁止出现在该消息 Trailer 中的字段已被丢弃（RFC 9112 §7.1.2）。

单步结果：

| 结果 | 含义 |
|---|---|
| `decode_need_input` | 需要更多输入（`finish_input()` 之后不再出现缺字节的 need_input，而是 `incomplete_body`）。 |
| `decode_output` | 内容字节；无传输编码时借用 `available`，否则借用 `scratch`。 |
| `http1_body_trailers` | chunked 正文的 Trailer 区段；在结束之前报告一次。 |
| `decode_complete` | 正文结束。 |
| `http1_body_decode_failure` | 失败，`error()` 为 `http1_body_decode_error`。 |

#### 10.3.3 `struct http1_body_decoder_options` 与 `class http1_body_decoder`

`http1_body_decoder_options` 给出接收 HTTP/1 正文的两个角色之间的差异：

| 字段 | 默认值 | 说明 |
|---|---|---|
| `body_limit_` | `protocol_byte_limit::unlimited()` | 限制 chunked 正文的 chunk 载荷字节，并独立限制每一层传输解码的输出（类型见 [`"ruvia/http_protocol.h"`](#api-http-protocol-h)）。定长内容不经此限制：调用方须在构造解码器之前自行限制已知长度。 |
| `obs_fold_` | `http1_trailer_obs_fold::reject` | Trailer 区段 obs-fold 处置（见 [`"ruvia/http1_chunked_body.h"`](#api-http1-chunked-body-h)）。 |
| `trailer_message_` | `http1_trailer_message::request` | Trailer 所属消息，决定丢弃哪些禁止字段。 |

服务端以 `http1_request_body_plan::framing()` 构造；客户端以 `http1_client_response_plan::framing()` 构造并设置 `obs_fold_ = accept`、`trailer_message_ = response`。定长内容直接转发，不经传输解码阶段。

| 成员 | 说明 |
|---|---|
| 构造函数 | 绑定分帧与配置。分帧中的编码不是传输编码时抛 `std::invalid_argument`；编解码器无法启动时抛 `http_content_codec_error`（见 [`"ruvia/http_content_codec.h"`](#api-http-content-codec-h)）。不可复制、不可移动。 |
| `decode(available, scratch, max_output_bytes)` | 推进一步。输出在分帧不含传输编码时借用 `available`，否则借用 `scratch`；须在改变任一存储或进行下一次调用前消费输出。仅在活动状态解码传输编码时要求 `scratch` 非空，否则抛 `std::invalid_argument`；重放终态不需要暂存区。`max_output_bytes` 必须为正（为 0 抛 `std::invalid_argument`），每步最多发布这么多字节。调用方从 `available` 中精确删除 `consumed_bytes()`。`finish_input()` 之后的 `decode()` 沿用同一 EOF 状态：可以排出已缓冲的输入/输出，但缺失的正文字节报告 `incomplete_body` 而不是请求更多输入。 |
| 传输解码缓冲区 | `decode()` 和 `finish_input()` 实际可写的 `scratch` 前缀不得与整个 `available` 重叠，包括下一条消息。重叠时抛 `std::invalid_argument`，不提交 EOF 或分块进度，可更换缓冲区重试。 |
| `finish_input(...)` | 声明 EOF（单调，不可撤销）并提供剩余缓冲字节；之后的调用可以排出解码器输出，但不会再请求网络输入。`close_delimited` 无编码时 EOF 即正常结束；`known_length` 与 `chunked` 在分帧结束前遇到 EOF 报告 `incomplete_body`。 |
| 删除的 `decode` / `finish_input` 重载 | `&& = delete` 拒绝临时或 `std::move` 后的解码器，避免结果中的 Trailer 视图借用即将销毁的 owner；`&` 上的输入删除重载拒绝任何元素为 `char` 的右值临时拥有型连续容器（`std::string`、`std::vector<char>`、`std::array<char, N>`），避免正文输出借用临时输入。两类限制互不替代。 |
| `discard_content()` | 自此起，分帧界定的内容被消费但不做传输解码、也不发布：单步只报告 need-input、Trailer、结束或分帧失败。用于接收方不得使用（`205` 响应，RFC 9110 §15.3.6）或不再需要（未读请求体）而连接仍可复用的内容。 |
| `extract_trailers() &` | 在 Trailer 事件后从左值解码器接管字段块，不逐字段复制（右值重载 `= delete`）；重复提取或没有 Trailer 时得到空块。 |
| `state()` | `active` / `finished` / `failed`。 |
| `reset()` | 以构造时的分帧与配置开始另一正文。重建已丢弃的传输解码器时若分配失败，原正文的状态和进度保持不变。已有编解码器无法重启时抛 `http_content_codec_error`，此后解码器不可用。 |

`decode()` / `finish_input()` 的结果不拥有正文或 Trailer。正文零拷贝借用 `available` / `scratch`；Trailer 借用在 `extract_trailers()`、下一次 `decode()`、`finish_input()`、`reset()` 或解码器析构时失效。入口对解码器和两个缓冲区均标注 `RUVIA_LIFETIMEBOUND`；显式传入视图不会延长底层存储的寿命。

Trailer 分配失败时，用同一输入重试，不推进调用方的读取游标。解码器记住本步已处理但尚未报告的前缀，重试成功后将其计入 `consumed_bytes()`，不重复解码或扣减配额。

下一次有效解码调用在继续排出传输解码输出前回收已发布的 Trailer 存储，沿用[分块解码器](#api-http1-chunked-body-h)的缓冲保留上限。

终态：已完成或已失败的解码器不再消费输入，`decode()` 与 `finish_input()` 以 0 消费字节重放终态结果，绝不触碰后续消息的字节，直到 `reset()`。

传输编解码器异常原样抛出，正文解码器进入 `failed`；即使随后调用 `discard_content()`，仍重放 `invalid_transfer_coding`，直到 `reset()`。

### 10.4 [`"ruvia/http1_chunked_body.h"`](../ruvia-http/include/ruvia/http1_chunked_body.h)
<a id="api-http1-chunked-body-h"></a>

HTTP/1 chunked 分帧的线格式常量、chunk-size 行格式化与增量 chunk 分帧解码器；`http1_body_decoder` 在 chunked 分帧下组合使用它。

#### 10.4.1 线格式常量与 `class http1_chunk_header`

| 符号 | 说明 |
|---|---|
| `http1_chunk_data_terminator` | 每个 chunk 数据之后的 CRLF。 |
| `http1_last_chunk_prefix` | 最后一个 chunk（零长度）行 `0\r\n`，其后跟 Trailer 字段行。 |
| `http1_trailer_section_terminator` | 结束 Trailer 区段的空行 CRLF。 |
| `http1_chunk_header(chunk_size)` | 格式化一个 chunk 的 chunk-size 行（小写十六进制、无前导零、无 chunk-ext，含结尾 CRLF），存放在对象内联存储中；不分配。分帧决定归调用方，本值只格式化线上前缀。 |
| `view()` | 返回借用对象内联存储的行文本；右值重载被删除，禁止从临时对象取出悬垂视图。 |

#### 10.4.2 错误、结果与选项

`http1_chunk_decode_error`：

| 成员 | 值 | 含义 |
|---|---|---|
| `invalid_framing` | 0 | 允许的前缀内 chunk 分帧或 Trailer 格式错误（含以裸 LF 结尾的行）。 |
| `body_limit_exceeded` | 1 | chunk 载荷累计超出 `body_limit_`。 |
| `framing_limit_exceeded` | 2 | 单个 chunk-size 行或每消息 chunk-ext 超出 `max_http_header_bytes`，或 Trailer 区段超出线面字节、规范化字段字节或字段数量预算。 |

`http1_chunk_decode_complete` 表示 chunked 正文结束（含零长度 chunk 与 Trailer 区段），只由解码器构造；`trailers()` 是收到的 Trailer 区段（无则为空），字段借用产生它的解码器（有效期见下）。

`http1_trailer_obs_fold`：收到的 Trailer 区段如何对待 obs-fold（RFC 9112 §5.2）。服务端可以拒绝携带它的请求（默认）；用户代理必须在解释响应字段值前把每个 obs-fold 替换为 SP，因此响应解码器接受它。

| 成员 | 值 | 含义 |
|---|---|---|
| `reject` | 0 | 出现 obs-fold 即 `invalid_framing`。 |
| `accept` | 1 | 接受 obs-fold：按字段语法与区段预算校验后，以 HTTP 展开形式发布（obs-fold 及相邻 OWS 合并为一个 SP）。 |

`http1_trailer_message`：解码器接收的 Trailer 属于哪种消息。发送方不得在该消息 Trailer 中生成的字段（RFC 9110 §6.5.1）不是分帧错误，而是被丢弃、不发布（RFC 9112 §7.1.2）。

| 成员 | 值 | 含义 |
|---|---|---|
| `request` | 0 | 按请求 Trailer 规则过滤。 |
| `response` | 1 | 按响应 Trailer 规则过滤。 |

`http1_chunked_body_decoder_options` 字段：`body_limit_`（默认不限，计 chunk 载荷字节，载荷可能仍是传输编码字节）、`obs_fold_`（默认 `reject`）、`trailer_message_`（默认 `request`）。

#### 10.4.3 `class http1_chunked_body_decoder`

增量 sans-I/O chunk 分帧解码器，不做传输解码。不可复制，可 `noexcept` 移动。

| 成员 | 说明 |
|---|---|
| 构造函数 | 绑定配置。 |
| `decode(available, max_body_bytes)` | 推进一步；每次最多发布 `max_body_bytes` 字节 chunk 载荷（为 0 抛 `std::invalid_argument`）。载荷 `decode_output` 借用 `available`，仅在其被修改前有效；不完整的分帧保持未消费，由调用方保留。发布 Trailer 时可能因分配抛 `std::bad_alloc`（已发布字段被清空）。 |
| 删除的 `decode` 重载 | `&& = delete` 拒绝临时或 `std::move` 后的解码器，因为完成结果可能借用解码器拥有的 Trailer；`&` 上的 `decode(input_type&&, ...) = delete` 拒绝任何元素为 `char` 的右值临时拥有型连续容器（`std::string`、`std::vector<char>`、`std::array<char, N>`），因为载荷视图借用输入。 |
| `state()` | `active` / `finished` / `failed`。 |
| `extract_trailers() &` | 首次完成事件后可从左值解码器接管字段块，无需复制（右值重载 `= delete`）；重复提取或没有 Trailer 时得到空块。 |
| `reset()` | 以构造时的配置开始新正文，仅保留不超过缓冲上限的 Trailer 存储。 |

`decode()` 仅在左值解码器上调用，并带 `RUVIA_LIFETIMEBOUND`；不会为延长结果寿命而复制正文或 Trailer。具名 owner 的用法如下，正文输入与解码器均须覆盖其各自的借用期：

```cpp
ruvia::http1_chunked_body_decoder decoder;
std::string wire = "0\r\n\r\n";
auto result = decoder.decode(wire);
if (const auto* done = result.get_if<ruvia::http1_chunk_decode_complete>()) {
    // 借用 done->trailers()，或用 decoder.extract_trailers() 接管字段块。
}
// ruvia::http1_chunked_body_decoder{}.decode(wire);  // 编译期拒绝临时 owner
// std::move(decoder).decode(wire);                  // 编译期拒绝右值 owner
// decoder.decode(std::string{"0\r\n\r\n"});         // 编译期拒绝临时输入 owner
```

分帧与上限契约：

- RFC 9112 不限制 chunk 数量；零长度 chunk 结束正文，因此空 chunk 不会重复出现。
- 每个 chunk-size 行（含扩展）与编码后的 Trailer 区段（含最终空行）各自独立受 `max_http_header_bytes`（64 KiB）约束。预算不足以补齐终止符时即报告 `framing_limit_exceeded`，不检查上限之后的字节。chunk-size 首字节不是十六进制数字时立即报告格式错误，不等换行。
- 同一消息所有 chunk-size 行中超出最短十六进制长度的字节（前导零与 chunk-ext）累计共享一份 `max_http_header_bytes` 预算（RFC 9112 §7.1.1），超出报告 `framing_limit_exceeded`（请求映射为 `413 chunked_framing_too_large`）。允许前缀内的格式错误仍报告 `invalid_framing`。
- **CRLF 分帧**：chunk-size 行、chunk 数据分隔符和尾部字段行出现裸 LF 或 CR 后紧跟非 LF 字节时立即拒绝（RFC 9112 §§2.2、7.1）；分包处只有 CR 时，保留它并等待 LF。
- Trailer 区段还须满足 `http_field_section_budget` 字节规则（每字段 `name.size() + value.size() + 4`，结束空行加 2；见 [`"ruvia/http_field_section_budget.h"`](#api-http-field-section-budget-h) 的 `http_trailer_section_budget()`）。obs-fold 按 `obs_fold_` 处理，禁止字段按 `trailer_message_` 丢弃。
- 完成结果按接收顺序发布剩余字段：字段名小写、值去掉首尾 OWS。字段归解码器所有，仅当区段保留了字段时才分配存储；借用在 `extract_trailers()`、下一次 `decode()`、`reset()` 或解码器被移动、被赋值、析构时失效。
- **缓冲回收**：下一次 `decode()` 或 `reset()` 使 Trailer 借用失效时，若字段目录和字节存储的总堆容量超过 4 KiB，则一并释放；校验失败或分配异常时同样回收。
- **分配失败**：保存 Trailer 抛出异常时，本次调用不提交分帧进度，可用相同输入重试。
- 终态：已完成或已失败的解码器不再消费输入，`decode()` 以 0 消费字节重放终态结果（完成结果不再携带 Trailer），直到 `reset()`。

#### 10.4.4 错误映射

| 错误 | 应答 |
|---|---|
| `invalid_framing` | `400`，code `invalid_chunked_body`，消息 `invalid chunked request body` |
| `body_limit_exceeded` | 等同 `make_http_protocol_error(http_request_body_failure::too_large)`：`413`，code `request_body_too_large` |
| `framing_limit_exceeded` | `413`，code `chunked_framing_too_large`，消息 `request body framing is too large` |

重载集归属见 10.3.1。

### 10.5 [`"ruvia/http1_server_response.h"`](../ruvia-http/include/ruvia/http1_server_response.h)
<a id="api-http1-server-response-h"></a>

服务端 HTTP/1 响应侧：响应头缓冲、最终/流式/临时/CONNECT/升级响应头规划与序列化、响应侧连接持久性提交。

#### 10.5.1 响应头校验错误模型

HTTP/1 响应头序列化与规划函数（`append_http1_response_head`、`commit_http1_final_response`、`prepare_http1_response_stream_head`、`prepare_http1_connect_response_head`、`prepare_http1_upgrade_response_head`）以 `tl::expected<..., http_response_head_error>`（多分支的 `prepare_http1_interim_response_head` 为三分支 `std::variant`）报告响应头校验失败（错误枚举定义于 [`"ruvia/http_response_head_error.h"`](#api-http-response-head-error-h)）；具体错误值包括 `http_response_head_error::invalid_message`（响应头违反 RFC 9110 / RFC 9112 规则或超出头部大小上限）与 `http_response_head_error::response_plan_mismatch`（计划与响应不一致）。

#### 10.5.2 `class http_response_head_buffer`

可复用的序列化响应头 scratch：小响应头保存在 `response_head_stack_bytes`（512）字节的内联数组中，超出后溢出到堆；跨请求只保留不超过 `response_head_retained_heap_bytes`（4 KiB）的堆容量。

| 成员 | 说明 |
|---|---|
| 默认构造 | 空内联状态，不分配。 |
| 复制赋值 | 复制对端已提交内容；堆替换成功后才发布内联字节与状态，分配失败时两端保持原有已提交内容。 |
| 复制构造 | 独立复制对端已提交的字节，无论其位于内联还是堆存储。 |
| 移动构造 / 移动赋值 | 不分配；接管对端堆存储并复制其已提交状态。赋值先发布完整内容，再释放目标的旧堆存储。 |
| `reset()` | 先发布空内联状态，再按 `response_head_retained_heap_bytes` 清理堆存储（超出则释放）。重新使内联 cursor 可用。 |
| `append(std::string_view value)` | 追加文本；`value` 可与本缓冲区存储别名，包括 `stack_cursor()` 返回的已写区间。剩余容量足够时，自追加不分配；内联放不下时溢出到堆。超出 `std::string::max_size()` 抛 `std::length_error`，分配失败抛 `std::bad_alloc`。 |
| `append(char value)` | 追加一个字符。 |
| `append_unsigned(value)` | 追加十进制数字。 |
| `reserve_additional(size)` | 在当前长度之上预留 `size` 字节；能放进内联剩余空间时不溢出。需要溢出时先在堆上分配，失败则仍保持内联状态（已取得的内联 cursor 不失效）。 |
| `view()` | 已提交内容；借用本缓冲区，右值重载被删除。 |
| `can_append_on_stack(size)` | 仍处于内联状态且剩余空间不少于 `size`。 |
| `append_generated(size, writer)` | 生成恰好 `size` 字节：内联放得下时把内联 cursor 交给 `writer` 并提交，否则预留堆空间、扩展堆长度后交给 `writer`。`writer` 必须 `noexcept` 地写满 `size` 字节（约束 `std::is_nothrow_invocable_r_v<void, writer_type&, char*>`）。 |
| `stack_cursor(bound) &` | `bound` 能放进当前内联剩余空间时返回当前末尾的未提交内联 scratch，否则（含已溢出到堆）返回 `nullptr`。这是容量检查，不是独占预留：缓冲区必须存活且地址不变，期间的其他修改可能改变逻辑末尾。右值重载被删除。 |
| `commit_stack(end)` | 把内联已提交长度设为 `end`（必须是本对象内联数组内的端点，允许 one-past 端点，也允许缩短内容）。已溢出到堆时抛 `std::logic_error`；空指针或不属于本对象数组的端点抛 `std::invalid_argument`；拒绝时保留已提交内容。对外来数组不做指针减法，即使端点取自另一个存活缓冲区。溢出后须先 `reset()` 才能再取得内联 cursor。 |

#### 10.5.3 响应头计划

`http1_response_content_source`：谁度量响应头声明的长度。

| 成员 | 值 | 含义 |
|---|---|---|
| `buffered` | 0 | 响应写出器按完整缓冲表示度量。 |
| `streamed` | 1 | 内容随头之后流出，长度由响应自身字段声明。 |

`http1_response_head_plan` 是最终 HTTP/1 响应头的唯一分帧协议值，把方法/状态的内容语义（`body_plan()`，见 [`"ruvia/http_response_body.h"`](#api-http-response-body-h)）绑定到 HTTP/1 规划器选定的确切线上分帧。只能经下列工厂取得：

- `known_length` + `buffered`：写出器以规范的 `Content-Length` 界定完整表示。
- `known_length` + `streamed`：响应自身的 `Content-Length` 界定流（RFC 9112 §6.3）；运行时写原始正文字节，拒绝超出声明长度的写入，流在不足声明长度时结束则关闭连接（RFC 9112 §8）。
- `chunked`：写出器独占规范的 `Transfer-Encoding: chunked`，运行时发出匹配的 chunk 帧；应用首部不能重定义分帧。
- `close_delimited`：响应没有声明的消息体长度。允许内容时运行时关闭连接来界定它，因此应用的 `Content-Length` 与 `Transfer-Encoding` 不会进入线上响应头。

| 成员 | 说明 |
|---|---|
| `framing()` | 选定分帧；借用本计划，右值重载被删除。 |
| `body_plan()` | 方法/状态的内容语义。 |
| `protocol_version()` | 请求的确切版本，用于序列化。 |
| `send_body()` | 缓冲响应在头之后是否写载荷字节：方法/状态允许正文且表示非空。 |
| `plan_http1_buffered_response_head(write_plan, connection_plan)` | 完整缓冲响应的头：`known_length(write_plan.content_length())`、`buffered`，正文语义取自 `write_plan`（由 [`plan_buffered_http_response_write()`](#api-http-response-body-h) 得到），版本取自 `connection_plan`。 |
| `plan_http1_response_stream_head(body_plan, connection_plan, framing)` | 由 `framing`（`chunked`、`close_delimited` 或响应自身声明的 `known_length`）界定的流式响应头，`streamed`。 |

响应长度语义：HTTP/1、HTTP/2 与 HTTP/3 共用同一 `Content-Length` 选择；HTTP/1 只在其上叠加 `chunked` 与 `close_delimited` 分帧，保留 HEAD 的表示元数据（HEAD 缓冲响应写出所选表示的长度）及 `204`、`205`（规范化为 `Content-Length: 0`）、CONNECT 规则。

#### 10.5.4 最终响应头、分块与 Trailer 序列化

`append_http1_response_head(response, head, plan, generated_date = std::nullopt)`：把已定稿的 HTTP/1 响应头序列化进调用方拥有的可复用 scratch。`plan` 必须描述同一响应表示。

- 线上顺序：状态行（`HTTP/1.1 <code> <reason>`，原因短语为空时仍保留 SP）；应用字段（跳过 `Content-Length` 与 `Transfer-Encoding`）；未显式设置且传入 `generated_date` 时的 `Date`；计划要求时的 `Transfer-Encoding: chunked`；规范 `Content-Length`；结束空行。
- 规范 `Content-Length` 的度量与写出共用同一十进制 token。`chunked` 分帧、以及允许内容的 `close_delimited` 不写 `Content-Length`；HEAD 等正文被抑制的响应保留表示长度元数据。
- 显式生成的 `Date` 必须为 IMF-fixdate；转发的 `Date` 原样保留。没有显式值时，若调用方提供 `generated_date`，则按 IMF-fixdate 写出 `Date` 行，`std::nullopt` 时不生成（协议层不访问系统时钟）。
- 分帧归计划所有（RFC 9112 §6.1）：应用设置的 `Transfer-Encoding` 只有在值（忽略 OWS 与 ASCII 大小写）恰为单个 `chunked` 时才作为分帧提示接受，并被计划自身的分帧替换：只有分块流写出规范的 `Transfer-Encoding: chunked`，缓冲、定长流、HTTP/1.0 关闭定界、HEAD 与 `204` / `205` / `304` 都不写出。其他任何值（`gzip`、`gzip, chunked`、`identity`、空值或畸形列表）声明了写出器不会施加的编码，返回 `http_response_head_error::invalid_message`。公开响应字段 setter 仍要求规范化字段值（首尾 SP/HTAB 在设置时以 `std::invalid_argument` 拒绝，见 [`"ruvia/http_response_headers.h"`](#api-http-response-headers-h)）；写出器去除 OWS 不放宽该入口契约。HTTP/2 的对应规则见 [`"ruvia/http2_connection.h"`](#api-http2-connection-h)。
- 先度量整个响应头再触碰输出：度量同时执行与请求解析相同的字段区段规则（[`"ruvia/http_field_section_budget.h"`](#api-http-field-section-budget-h)）。
- 写出时按当前字段复核：`101` 与 `426` 必须列出升级协议。`101` 必须使用握手准备函数返回的计划，且不能再添加正文、分帧字段、`Trailer` 或关闭选项。写出时逐项比对准备时选定的协议和顺序，协议名忽略大小写，版本逐字匹配；等价的分行和分隔空白不影响匹配。更换协议或用普通分帧工厂重建 `101` 计划会返回 `response_plan_mismatch`（[RFC 9110 §7.8](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.8)）。选择 `connect-udp` 的 `101` 还须满足 [CONNECT-UDP 响应规则](#api-http-connect-udp-h)；`426` 只是通告，不受该握手规则限制。`Keep-Alive` 和 `Proxy-Connection` 都必须在 `Connection` 中列出各自的字段名（[RFC 9110 §7.6.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.6.1)）。允许内容的普通流式响应不能用 `no_content` 定界。
- 返回值错误（不触碰 `head`）：计划状态或表示与 `response` 不一致、正文计划的方法与连接计划已绑定的方法不同，均返回 `http_response_head_error::response_plan_mismatch`。以下情形若仍计划复用 HTTP 连接，也返回该错误：正文靠 EOF 定界、显式 `Connection: close`、`101` 切换协议、CONNECT 建立隧道或遭拒。HEAD 等无正文响应不靠 EOF 定界。方法不支持相应的 `206` / `304` / `416`、显式 `Content-Length` 非法、`2xx` CONNECT 违反隧道定界、`Transfer-Encoding` 非恰好 `chunked`、HTTP/1.0 分块计划、字段违反多行/分帧规则或超出大小上限均返回 `http_response_head_error::invalid_message`。缓冲区增长失败抛 `std::length_error` / `std::bad_alloc`。

`append_http1_response_head(const http1_upgrade_response_head& response, head, generated_date = std::nullopt)`：将已校验的 HTTP/1.1 `101 Switching Protocols` 升级响应头（见 [`"ruvia/http_response.h"`](#api-http-response-h)）序列化进可复用 `head` scratch；未显式设置 `Date` 且提供 `generated_date` 时按 IMF-fixdate 写出 `Date` 行；超出字段区段预算时在修改 `head` 前返回 `http_response_head_error::invalid_message`。

`append_http1_response_trailers(output, trailers)`：只追加 Trailer 字段行，chunk 定界符归调用方；区段为空时无操作，输入可与 `output` 别名。`append_http1_chunk(output, payload)` 追加单个非空 HTTP/1.1 分块（`<hex>\r\n<payload>\r\n`，空载荷为无操作，避免误发终止零块）；`append_http1_final_chunk(output, trailers)` 事务性追加 `0\r\n`、可选 Trailer 与结尾 `\r\n`。输入均可与 `output` 别名，分配失败保留原内容。

#### 10.5.5 临时响应

`http1_interim_connection_disposition`：编码临时响应后的连接生命周期。RFC 9112 要求 `Connection: close` 的发送方在含该选项的响应之后开始关闭，即使这会使请求得不到最终响应。

| 成员 | 值 | 含义 |
|---|---|---|
| `unchanged` | 0 | 临时响应不改变连接生命周期。 |
| `close_after_interim_response` | 1 | 临时响应含 `Connection: close`，写完该临时响应后立即开始关闭连接。 |

`prepare_http1_interim_response_head(response, head_buffer)`：不分配的 HTTP/1.1 临时响应头写出器（`http_interim_response_head` 见 [`"ruvia/http_response.h"`](#api-http-response-h)）。

- 在触碰输出之前按 [`http_field_section_budget`](#api-http-field-section-budget-h) 校验完整的借用字段集（`max_http_header_fields` 行、`max_http_header_bytes` 即 64 KiB，含状态行与结束空行）；无法发送的头返回 `http_response_head_error::invalid_message`：`Content-Length`、`Transfer-Encoding`、`Trailer`、`TE` 字段，重复的单例字段，非法字段，非法 `Connection` / `Upgrade`，有 `Upgrade`、`Keep-Alive` 或 `Proxy-Connection` 而 `Connection` 未列出相应选项，超出大小上限。
- `head_buffer` 不足时返回 `http1_interim_response_buffer_too_small`，其 `required_head_bytes()` 给出所需字节数；输出未被修改。
- 成功时事务性地写入 `head_buffer` 前缀（字段可与 `head_buffer` 别名），返回 `prepared_http1_interim_response`：`head()` 借用调用方输出缓冲中的已编码字节，`RUVIA_LIFETIMEBOUND` 标注这一依赖；结果不借用 `response`。`connection_disposition()` 给出上表处置。
- 不注入 `Server` 或 `Date`：编码的字段恰为 `http_interim_response_head` 所表示的字段。
- 两个结果类型只由该函数构造。

#### 10.5.6 流式响应计划与连接提交

`http1_response_stream_plan`（只由 `plan_http1_response_stream()` 构造）是纯 HTTP/1 的流式响应提交前计划：运行时只提供类型化的产品策略（如每连接请求数上限）与请求体消费状态；HTTP 保留请求的关闭策略与候选分帧，直到响应状态已知。

| 成员 | 说明 |
|---|---|
| `framing()` | 响应未在提交时声明自身长度时，承载正文的流使用的分帧：HTTP/1.1 为 `chunked`，HTTP/1.0 为 `close_delimited`。 |
| `request_connection_plan()` | `apply_request_body_consumption(connection_plan, consumption)` 的结果。 |
| `close_policy()` | 运行时给出的产品策略。 |
| `request_method()` | 请求的 `http_known_method`。 |
| `plan_http1_response_stream(...)` | 由已提取的 `(request, connection_plan)`、`http1_parsed_request` 或左值 `http1_server_request_parser` 给出计划。独立计划不能覆盖请求的 `Connection: close` 或 HTTP/1.0 未声明 `keep-alive` 时的默认关闭（[RFC 9112 §9.3](https://www.rfc-editor.org/rfc/rfc9112.html#section-9.3)）；未标明隧道时仍按 CONNECT 方法处理。路由在流式输出前已读完请求体时传 `complete`；请求体未读时传 `body_plan_.consumption_if_unread()`。提交时据此区分需要关闭定界的 HTTP/1.0 带正文流与已自定界的正文被抑制响应。 |

`http1_connection_close_field_policy` 与 `mark_http1_connection_close(response, field_policy)`：运行时的关闭裁决优先于 keep-alive，在套接字生命周期决定之后把响应的全部 `Connection` 字段合并为一个。

| 成员 | 值 | 含义 |
|---|---|---|
| `close_only` | 0 | 合并后的基础值为 `close`。 |
| `preserve_upgrade` | 1 | 基础值为 `close, Upgrade`：响应保留的 `Upgrade` 字段要求 `Connection` 列出 `Upgrade` 选项。 |

合并规则：移除 `Keep-Alive` 字段，去掉原有的 `close`、`keep-alive`、`Upgrade` 选项，保留 `Connection` 中声明的其他逐跳字段名（包括 `Proxy-Connection`，RFC 9110 §7.6.1），追加在基础值之后；结果以替换方式写回单个 `Connection` 字段。可能因分配抛出。

`commit_http1_final_response(response, plan)`：在运行时并入请求体完成状态与服务端策略之后，提交缓冲响应的 HTTP/1 持久性。提交 `206` 时，未设置正文按已知长度 `0` 校验，不能满足字节范围或 `multipart/byteranges`；未知长度的流式响应使用 `prepare_http1_response_stream_head()`（[RFC 9110 §15.3.7](https://www.rfc-editor.org/rfc/rfc9110.html#section-15.3.7)）。

- 成功的 CONNECT 在响应头后立即进入隧道，不能作为普通 HTTP 响应提交。此函数和 `prepare_http1_response_stream_head()` 对 CONNECT 的 `2xx` 均返回 `http_response_head_error::invalid_message`，须改用 `prepare_http1_connect_response_head()`（RFC 9110 §9.3.6、RFC 9112 §6.3）。
- 响应自带 `Connection: close`，或隧道请求（CONNECT）的最终响应不是 `2xx`（失败的 CONNECT 绝不成为隧道，RFC 9931 §8），计划收紧为关闭。
- 关闭时调用 `mark_http1_connection_close()`（响应有 `Upgrade` 字段时用 `preserve_upgrade`）。
- 可复用时：响应有 `Upgrade` 字段时补齐 `Connection` 的 `Upgrade` 选项；请求使用 HTTP/1.0 或响应带 `Keep-Alive` 字段时补齐 `keep-alive` 选项。已有 `Connection` 行被扩展而不是替换。
- 成功时返回的计划保留确切请求版本供响应头序列化。无法发送的头（例如没有 `Upgrade` 协议的 `426`、`Transfer-Encoding` 不是恰好 `chunked`，或 `Proxy-Connection` 未在 `Connection` 中声明）在修改响应之前返回 `http_response_head_error::invalid_message`。提交不会自动补 `Proxy-Connection` 选项。

直接组装最终响应计划或提交后改动字段时，写出器仍按计划补发缺失的 `Connection: close` 或 HTTP/1.0 复用所需的 `Connection: keep-alive`，不改动原响应。`101` 和成功的 CONNECT 交接不补发这些选项（[RFC 9112 §§9.3、9.6](https://www.rfc-editor.org/rfc/rfc9112.html#section-9.6)）。

`prepare_http1_response_stream_head(response, plan, trailer_intent)`：流式响应提交。

- 分帧选择（RFC 9112 §6.3）：正文开放且无 `Transfer-Encoding` 提示时，显式 `Content-Length` 在任一 HTTP/1 版本上选择 `known_length`（`response_head_plan().framing().content_length()` 给出长度），连接可复用，不承载 Trailer；非法长度返回 `invalid_message`，不回退到其他分帧。未声明长度或提示 `chunked` 时使用计划的 `chunked`（HTTP/1.1）或 `close_delimited`（HTTP/1.0）并移除 `Content-Length`。HEAD 和 `304` 可保留合法的表示长度。定长流的超长与不足由驱动拒绝并关闭连接（RFC 9112 §8）。
- 连接：仅当请求连接计划与运行时策略都允许复用，且分帧不是 `close_delimited`（或正文被抑制，已自定界）时保持复用，否则要求关闭；连接选项与缓冲响应遵循相同的提交规则。
- 响应随后按 `http_response_stream_commit_plan`（见 [`"ruvia/http_response_stream.h"`](#api-http-response-stream-h)，`trailer_intent` 同样定义于该头）经 `prepare_http_response_stream_head()` 规范化。
- 返回的 `prepared_http1_response_stream` 把请求/版本/运行时约束与响应方法/状态和 `Connection` 选项合并，并把确切首部字节绑定到权威连接计划：`response()`（仅左值只读访问以守护已校验不变量，右值重载被删除）、`take_response() && noexcept`（零拷贝移出规范化后的 `http_response`，移出后 `response_head_plan()`、`commit_plan()` 与 `connection_plan()` 仍可读）、`response_head_plan()`（传给 `append_http1_response_head()`）、`commit_plan()`、`connection_plan()`（提交后的权威连接计划）。
- 错误：与 `commit_http1_final_response()` 及 `prepare_http_response_stream_head()` 相同。请求和单独传入的连接计划必须使用同一 HTTP/1 版本（RFC 9112 §§6.1、9.3），且请求方法必须与连接计划已绑定的方法一致。违反任一约束返回 `http_response_head_error::response_plan_mismatch`。

#### 10.5.7 CONNECT 与协议升级

| 函数 | 说明 |
|---|---|
| `prepare_http1_connect_response_head(response, version)` | 成功的 CONNECT 响应头结束 HTTP 分帧并把连接交给双工字节流，载荷属于该流而不是 HTTP 响应。要求 `version` 为 `http10` 或 `http11`、状态为 `2xx` 且不是表示范围响应 `206`。准备与写出时均拒绝正文（含外部正文）、`Content-Length`、`Transfer-Encoding`、`Trailer` 与 `Connection: close`（RFC 9110 §§6.4.1、9.3.6、15.3.7，RFC 9112 §§6.3、9.6）。违约返回 `http_response_head_error::invalid_message`。认证质询参数判重可能因分配失败抛 `std::bad_alloc`。成功返回 `close_delimited`、`streamed` 的计划，正文语义按 CONNECT 方法与响应状态计算。 |
| `http1_request_offers_upgrade(request)` | RFC 9110 §7.8：HTTP/1.1 请求是否要求切换协议，即 `Upgrade` 字段提供至少一个协议，且 `Connection` 列出 `upgrade` 选项。其他请求的 `Upgrade` 被忽略，CONNECT 的也被忽略（其 `2xx` 建立隧道）；字段畸形时返回 `false`。 |
| `prepare_http1_upgrade_response_head(response, request)` | 基于只读 `response`（不含内容、分帧或 `Trailer` 声明的响应头）构建独立的 `101 Switching Protocols` [`http1_upgrade_response_head`](#api-http-response-h)，之后 HTTP/1.1 连接承载它所指定的协议（RFC 9110 §§7.8、15.2.2）：使用响应自己的 `Upgrade` 字段，否则取请求提供的第一个协议；缺少时补上 `Connection` 的 `Upgrade` 选项。选择 `connect-udp` 或 `connect-ip` 时还要校验请求和唯一的协议选择，缺少时补 `Capsule-Protocol: ?1`。请求未提供升级、响应选择了请求未提供的协议、握手不合规，或响应携带内容、分帧字段或 `Trailer` 声明时返回 `http_response_head_error::invalid_message`（不修改 `response`）。随后用 `append_http1_response_head(const http1_upgrade_response_head&, ...)` 写出，连接不再回到 HTTP。 |

自定义协议升级时，若请求或 `101` 响应以单个 `Capsule-Protocol: ?1` 声明使用 Capsule，双方均不得有 `Content-Length`（包括 `0`）、`Content-Type` 或 `Transfer-Encoding`。服务端在准备响应和写出响应头时均检查此约束，避免准备后新增的字段与握手冲突（RFC 9297 §§3.2、3.4）。

示例（缓冲响应头；请求来自 10.2 的解析器，`response` 由应用生成）：

```cpp
const auto committed = ruvia::commit_http1_final_response(
    response, ruvia::apply_request_body_consumption(parser.connection_plan(), consumption));
if (committed) {
    const auto head_plan = ruvia::plan_http1_buffered_response_head(
        ruvia::plan_buffered_http_response_write(parser.request().known_method(), response), *committed);
    ruvia::http_response_head_buffer head;  // 跨请求复用，下一请求前 reset()
    if (ruvia::append_http1_response_head(response, head, head_plan)) {
        // 写出 head.view()；head_plan.send_body() 时再写正文
        // committed->close_policy() == close_after_response 时写完后关闭
    }
}
```

### 10.6 [`"ruvia/http1_client_request.h"`](../ruvia-http/include/ruvia/http1_client_request.h)
<a id="api-http1-client-request-h"></a>

出站 HTTP/1.1 请求头写出与流式请求内容规划。这些是与传输无关的 HTTP 值：`http_origin_view` 与 `http_request_head_view` 借用其字符串存储；响应内容由遵循分帧计划的外部 sans-I/O 驱动拥有；套接字/TLS 配置、连接池、重定向上限与超时也属于驱动。

#### 10.6.1 `class http1_client_exchange_state`

恰好一次 HTTP/1 响应交换的拥有型协议事实：方法、实际生效的关闭策略、初始请求内容状态，以及请求提供的 `Upgrade` 值。准备请求时从真正进入线上计划的事实创建它；转交给响应解析器后，不再依赖调用方的方法与首部存储。只有提供 `Upgrade` 时需要拥有动态存储，普通请求不分配。不可复制、不可移动赋值，仅可移动构造；唯一来源是 `prepared_http1_client_request::take_exchange_state()`。

#### 10.6.2 线策略与准备错误

`http1_request_target_form`：非 CONNECT 请求行的目标形式（RFC 9112 §3.2）；CONNECT 总是 authority-form。

| 成员 | 值 | 含义 |
|---|---|---|
| `origin` | 0 | origin-form，或 `OPTIONS *` 的 asterisk-form：请求直接发往源站（§3.2.1）。 |
| `absolute` | 1 | absolute-form，用于经正向代理的请求（§3.2.2）：以源站的 `http://` / `https://` scheme 与 authority 前缀 origin-form 目标，生成的 `Host` 携带同一 authority（§3.2）；`OPTIONS *` 写为 authority 加空路径（§3.2.4）。 |

`http1_client_request_wire_policy`：请求准备中仅属 HTTP/1 的线上选择。请求的 expectation 与字段来源随 `http_request_head_view` 给出；运行时在释放 continue 门控正文之前等待多久属于运行时策略，不是 HTTP 消息模型设置。

| 字段 | 默认值 | 说明 |
|---|---|---|
| `close_policy_` | `http1_close_policy::allow_reuse` | `close_after_response` 时（调用方 `Connection` 未含 `close`）生成 `Connection: close`。调用方 `Connection: close` 同样使交换状态的关闭策略为 `close_after_response`。 |
| `target_form_` | `http1_request_target_form::origin` | 非 CONNECT 请求行的目标形式。 |
| `request_target_policy_` | `http_request_target_policy::strict_rfc3986` | 请求目标路径/查询语法策略（见 [`"ruvia/http_uri.h"`](#api-http-uri-h)）：`strict_rfc3986` 仅接受 RFC 3986 ASCII 字节，`proxy_preserve_utf8` 允许保留良构非 ASCII UTF-8 字节；传入非法枚举值时请求准备返回 `invalid_target`。 |

`http1_client_request_prepare_error`（`http1_client_request_prepare_error_message()` 返回对应的静态英文诊断文本）：

| 成员 | 值 | 含义 |
|---|---|---|
| `invalid_method` | 0 | 方法不是合法 token。 |
| `invalid_target` | 1 | 目标不满足 `request_target_policy_` 下的 origin-form（或 `OPTIONS` 的 `*`），或 `request_target_policy_` 为非法枚举值。 |
| `invalid_connect_authority` | 2 | CONNECT 的 `authority_` 缺失，或不是端口非零的 `host:port`（RFC 9110 §9.3.6）。 |
| `unsupported_protocol` | 3 | `protocol_` 表示 HTTP/1.1 无法承载的请求：extended CONNECT、除 `connect-udp` 之外的 Upgrade，或其他方法上的协议（`kind()` 无值）。 |
| `invalid_header` | 4 | 字段名/值非法、字段语义不合法、`field_source_` 越界，或 CONNECT-UDP 握手校验失败。 |
| `host_header_managed_by_writer` | 5 | 调用方提供了 `Host`；`Host` 由写出器生成。 |
| `content_length_managed_by_writer` | 6 | 调用方提供了 `Content-Length`；长度由内容计划生成。 |
| `transfer_encoding_unsupported` | 7 | 调用方提供了 `Transfer-Encoding`；写出器只生成自己的 `chunked`。 |
| `trailer_requires_chunked_content` | 8 | `Trailer` 声明了至少一个字段名，但请求未使用 chunked 分帧（RFC 9112 §7.1.2）。空列表不声明字段，不要求 chunked（RFC 9110 §6.6.2）。 |
| `expect_header_managed_by_writer` | 9 | 调用方提供了 `Expect`；它由 `expectation_` 生成。 |
| `invalid_connection` | 10 | `Connection` 列表畸形、有 `Keep-Alive` 或 `Proxy-Connection` 字段但未列出各自的同名选项，或点名了下一跳仍须看到的字段：分帧字段、`Host`、请求来源元数据（`Forwarded`、`X-Forwarded-For`、`X-Forwarded-Proto`、`X-Forwarded-Host`）或面向所有接收方的字段（RFC 9110 §7.6.1）；CONNECT-UDP 请求中调用方提供任何 `Connection` 字段。 |
| `invalid_upgrade` | 11 | `Upgrade` 列表畸形；CONNECT-UDP 请求中调用方提供任何 `Upgrade` 字段。 |
| `upgrade_connection_option_required` | 12 | 有 `Upgrade` 而 `Connection` 未列出 `upgrade`。 |
| `te_connection_option_required` | 13 | 有 `TE` 而 `Connection` 未列出 `TE`。 |
| `expectation_without_content` | 14 | `100-continue` expectation 但没有非空内容。 |
| `content_forbidden_for_method` | 15 | TRACE 上将跟随内容，或 CONNECT / 协议升级请求带任何内容计划（含 `bytes("")`）。 |
| `options_content_type_required` | 16 | 新生成（`generated`）的 OPTIONS 请求带内容却没有 `Content-Type`（RFC 9110 §9.3.7）。 |
| `header_too_large` | 17 | 请求头超出字段区段上限。 |
| `invalid_close_policy` | 18 | `close_policy_` 不是有效枚举值，或 `connect-udp` 升级要求在响应后关闭连接。 |
| `invalid_expectation` | 19 | `expectation_` 不是有效枚举值。 |
| `invalid_target_form` | 20 | 未知的目标形式，或 CONNECT 上使用 `absolute`。 |

#### 10.6.3 `prepare_http1_client_request`

`prepare_http1_client_request(origin, request, head_buffer, policy)` 为直连源站或（absolute-form）正向代理准备一个 HTTP/1.1 请求头。它在触碰调用方缓冲区之前校验完整请求，生成 `Host` 与精确的 `Content-Length`，并返回分离的头/内容视图，供 writev 式 I/O 或 `Expect: 100-continue` 门控使用。普通请求不分配；Upgrade 请求只拥有其提供的协议值以便之后校验 `101`。

结果（三选一）：

| 结果 | 说明 |
|---|---|
| `prepared_http1_client_request` | 成功；见下表。 |
| `http1_client_request_buffer_too_small` | `head_buffer` 不足，`required_head_bytes()` 给出所需字节数；缓冲区未被修改。只由准备函数构造。 |
| `http1_client_request_prepare_error` | 请求无法以 HTTP/1.1 发送（10.6.2）；缓冲区未被修改。 |

请求种类由 `request.kind()`（见 [`"ruvia/http_request_head_view.h"`](#api-http-request-head-view-h)）选择请求行：

- `regular`：`origin`（[`"ruvia/http_authority.h"`](#api-http-authority-h)）提供 scheme 与 authority（`Host`，以及 absolute-form 的目标前缀）；不读取 `request.scheme_` 与 `request.authority_`。端口等于 scheme 默认端口（`http` 80、`https` 443）时省略。
- `connect`：authority-form 指向 `request.authority_`（须带非零端口），端口总是写出，同一 token 用于目标与 `Host`；不写 `origin`（RFC 9112 §3.2.3）。转发不受信任的 TCP 载荷时，RFC 9931 §8 要求驱动等到成功的隧道计划之后才发送该载荷，除非 `close_after_response` 使请求带 `Connection: close`。
- `protocol_upgrade` 且 `protocol_` 为 `connect-udp`：生成 RFC 9298 §3.2 的 `GET` Upgrade 请求到 `origin`。校验 `Capsule-Protocol`；`Upgrade` 与 `Connection` 归写出器所有。须允许 `101` 切换，因此 `close_after_response` 在写出前返回 `invalid_close_policy`。RFC 9931 §6.3 禁止在服务器成功的协议升级响应之前发送 UDP 载荷。
- `extended_connect` 没有 HTTP/1.1 形式，返回 `unsupported_protocol`。

校验顺序：先校验线策略（`invalid_close_policy`、`invalid_expectation`、`invalid_target_form`，非法 `request_target_policy_` 映射为 `invalid_target`），再按种类校验请求行、字段、内容与上限。

HTTP/1.1 CONNECT-UDP 在暂存字段前先检查字段数量，为自动生成的 `Connection` 和 `Upgrade` 留出预算；超限直接返回 `header_too_large`。

即使通过普通请求显式提供 `Upgrade` 列表，只要包含 `connect-udp` 或 `connect-ip`，也必须用无正文的 `GET`，不能要求关闭连接、携带内容分帧（含零长度）、`Content-Type`、`Content-Encoding` 或 `Trailer`（RFC 9297 §3.2、RFC 9298 §3.2、RFC 9484 §4.2）。这只校验 HTTP 握手，不解析应用自定的 URI 模板。

生成规则：

- 请求行之后依次写 `Host`、调用方字段（按原顺序）、内容分帧字段（`Content-Length` 或 `Transfer-Encoding: chunked`）、`Expect: 100-continue`（`expectation_` 要求时）、生成的 `Connection: close`、结束空行。生成的端口与 `Content-Length` token 由度量与写出共用。
- 多行 `Cookie` 按原顺序用 `; ` 合并为一行，跳过空片段，按实际写出的字段计量（RFC 10025 §5.8.1、RFC 9113 §8.2.3）。
- `Expect` 归写出器所有（`request.expectation_`），因此写出的字段与得到的内容门控不会不一致。
- `Keep-Alive`、`Proxy-Connection` 必须在 `Connection` 中各自列出同名选项；`keep-alive` 不能代替 `Proxy-Connection`（RFC 9110 §7.6.1）。不建议生成 `Proxy-Connection`（RFC 9112 附录 C.2.2）。
- 字段来源 `request.field_source_`（`generated` / `forwarded`）的值语义见 [`"ruvia/http_request_head_view.h"`](#api-http-request-head-view-h)；`forwarded` 时 `Upgrade` 按接收方规则容忍空列表成员，OPTIONS 内容不要求 `Content-Type`（该要求只针对新生成的请求），写出器也不补造该字段。
- 内容计划（[`"ruvia/http_request_content_plan.h"`](#api-http-request-content-plan-h)）按 HTTP/1 线上形态规范化后由 `content()` 返回：自行生成的非 Upgrade `POST`、`PUT`、`PATCH`、`QUERY` 将 `none()` 规范化为显式空内容，其他方法及转发请求保留 `none()`，不补长度字段。已知长度写 `Content-Length`，其中 `known_length(n)` 在 `n > 0` 时转为 `streaming(n)`，`known_length(0)` 通常转为 `bytes("")`。`TRACE` 不发送内容，也不生成长度字段：`known_length(0)` 转为 `none()`，`bytes("")` 和 `streaming(0)` 保留本地计划（RFC 9110 §§8.6、9.3.8）。无长度的 `streaming()` 写 `Transfer-Encoding: chunked`。
- 别名：元数据文本与首部描述符数组可以与 `head_buffer` 重叠，成功的准备在覆盖输出前已消费它们。借用的内容不得与写出的头字节重叠；它可以位于 `head_buffer` 未使用的尾部，并须在运行时发送前保持不变。
- 分配失败（仅 Upgrade 值的拥有存储）发生在修改输出之前，准备保持事务性。

`prepared_http1_client_request`（事务性准备好的 scatter-gather 请求）：

| 成员 | 说明 |
|---|---|
| `head()` | 指向调用方 `head_buffer` 的请求头字节；右值重载被删除。 |
| `content()` | 规范化后的内容计划：无内容、带借用字节的已知长度（含显式空内容）、或流式（无长度时 chunked）。借用字节须保持存活且不变直到发送。右值重载被删除。 |
| `continue_gated()` | 写出器已生成 `Expect: 100-continue`：I/O 所有者单独发送头，在收到 `100 Continue` 后或按其有限等待策略释放内容。 |
| `take_exchange_state() &&` | 移出独立的响应侧协议事实（`std::move(prepared).take_exchange_state()`）；之后 `head()` 与 `content()` 仍可读取，用于写请求或显式重试。 |

#### 10.6.4 `class http1_request_content_writer`

绑定到成功准备的流式请求的不可变分帧事实（前置条件：`prepared.content().streaming_content() != nullptr`；对非流式请求构造的写出器处于停止状态，所有规划返回 `stopped`）。声明了长度的流式内容按 `Content-Length` 原样写出；无长度时按 chunked 分帧。两阶段协议：`plan_*` 产出分段且不改变已提交计数，传输写完后 `commit_*` 提交。

`http1_request_content_write_error`：

| 成员 | 值 | 含义 |
|---|---|---|
| `awaiting_continue` | 0 | 请求带 continue 门控且尚未 `release_content()`。 |
| `stopped` | 1 | 写出器已 `abort()`、已完成，或请求不是流式内容。 |
| `write_pending` | 2 | 已有一个规划的 chunk 或结束分段尚未提交。 |
| `length_overflow` | 3 | 已提交字节加本次载荷超出 `std::uint64_t`。 |
| `length_mismatch` | 4 | 定长内容：本次载荷超出剩余声明长度，或结束时已提交字节不等于声明长度。 |
| `invalid_trailer` | 5 | Trailer 字段非法或为 Trailer 中禁止的字段。 |
| `trailers_require_chunked` | 6 | 定长内容不能携带 Trailer。 |
| `output_too_small` | 7 | `plan_finish()` 的 `buffer` 放不下结束分段。 |
| `header_too_large` | 8 | 最后 chunk 行与 Trailer 区段超出 Trailer 区段预算。 |

| 成员 | 说明 |
|---|---|
| 构造函数 | 从 `prepared` 读取门控（`continue_gated()`）与可选声明长度；不保留对 `prepared` 的引用。 |
| `release_content()` | 解除 continue 门控：收到 `100 Continue` 时或驱动的有限等待超时时调用。 |
| `abort()` | 传输失败或收到 `request_content_signal() == exchange_complete` 时中止未完成的上传，不隐式发送 FIN。仅收到提前的最终响应不足以停止已放行的上传（RFC 9110 §7.5）。之后所有规划返回 `stopped`，提交抛 `std::logic_error`。 |
| `plan_chunk(payload)` | 规划一个载荷分段。定长内容的 `prefix()` / `suffix()` 为空；chunked 且载荷非空时 `prefix()` 为十六进制 chunk-size 行、`suffix()` 为 CRLF；chunked 的空载荷不产生分帧（零长度 chunk 会结束正文）。载荷在 `commit_chunk()` 之前保持借用。 |
| 删除的 `plan_chunk` 重载 | 拒绝右值临时拥有型连续范围（`std::string`、`std::vector<char>`、`std::array<char, N>` 等）与 `std::initializer_list<char>`：`payload()` 借用输入，临时对象会在写出前销毁。左值与借用范围（`std::span`、`std::string_view`）照常绑定。 |
| `commit_chunk()` | 传输已消费规划的 chunk 后提交，累计载荷字节。没有待提交 chunk、已停止或已完成时抛 `std::logic_error`。 |
| `plan_finish(buffer, trailers = {})` | 规划结束分段并返回指向 `buffer` 的视图：chunked 时为 `0\r\n`、Trailer 字段行与结束空行；Trailer 预算不计 `0\r\n`。定长内容返回空视图，仍须成功 `commit_finish()`。`trailers` 为同步消费的 [`argument_list<http_header_view>`](#api-borrowed-text-h)（接受 `{...}` 花括号列表与临时容器），各字段名与值在返回前编码进 `buffer`（可与 `buffer` 别名）。失败时 `buffer` 不变。 |
| `commit_finish()` | 结束分段已发送后提交，写出器进入完成状态。没有待提交结束分段、已停止或已完成时抛 `std::logic_error`。 |
| `finished()` | 是否已成功 `commit_finish()`。 |

`chunk` 是写出器产出的只读分段快照：不允许默认构造，也不暴露可写的前缀缓冲、长度及载荷成员。保留具名 `chunk`，以 `prefix()`、`payload()`、`suffix()` 组成 scatter-gather 写入。

- `prefix()` 借用 `chunk` 自身的内联存储，只允许左值调用（右值重载被删除）；`chunk` 必须存活且不变，直到传输已消费前缀。
- `payload()` 仍借用原始输入，寿命独立于 `chunk`，调用方须保留输入直到消费完成。
- `suffix()` 指向静态常量，不借用 `chunk`。
- 复制或移动 `chunk` 保留独立的内联前缀与原有载荷借用，不分配、不复制载荷。

示例（流式 chunked 上传；`request` 的内容为 `http_request_content_plan::streaming()`）：

```cpp
std::array<char, 4096> head_buffer;
auto result = ruvia::prepare_http1_client_request(origin, request, head_buffer);
auto* prepared = std::get_if<ruvia::prepared_http1_client_request>(&result);
// 写出 prepared->head()
ruvia::http1_request_content_writer writer(*prepared);
ruvia::http1_client_response_parser parser(std::move(*prepared).take_exchange_state());

const auto planned = writer.plan_chunk(std::span<const char>(data));  // data 为左值缓冲
if (planned) {
    // writev(planned->prefix(), planned->payload(), planned->suffix())，完成后：
    writer.commit_chunk();
}
std::array<char, 256> tail;
const auto finish = writer.plan_finish(tail);
// 写出 *finish 后：
writer.commit_finish();
(void)parser.complete_request_content();
```

### 10.7 [`"ruvia/http1_client_response.h"`](../ruvia-http/include/ruvia/http1_client_response.h)
<a id="api-http1-client-response-h"></a>

客户端 HTTP/1 响应头状态机：增量解析 `1xx` 临时响应与最终响应头，给出定长/分块/关闭定界的响应体分帧、CONNECT 隧道或协议升级决定（正文由 [`http1_body_decoder`](#api-http1-message-body-h) 解码）。

#### 10.7.1 内容完成状态与 `class http1_client_response_plan`

`http1_client_request_content_completion_status`：通知交换“外部运行时已写完准备好的请求内容计划中的每个字节”的结果。带内容的请求必须先有此事件，才能接受 `101 Switching Protocols`。

| 成员 | 值 | 含义 |
|---|---|---|
| `completed` | 0 | 本次调用记录了内容完成。 |
| `already_complete` | 1 | 内容此前已完成（或本来没有内容），状态不变。 |
| `exchange_terminal` | 2 | 响应头解析已终止（`finished` / `failed`）；这不是让外部请求写出器停止的指令，应遵循计划的内容信号。 |

`http1_client_response_plan` 是不可变的 RFC 9110/9112 响应分帧与生命周期契约，只由解析器构造。一个响应头恰好是下列之一：临时响应、由 HTTP/1 分帧界定的最终响应、CONNECT 隧道、协议升级。分帧直接反映消息长度优先级与内容语义：`no_content` 是不能携带内容的最终响应（HEAD、`204`、`304`），而长度为 0 的 `known_length` 仍有分帧。

| 成员 | 说明 |
|---|---|
| `informational()` | `1xx`（`101` 除外）临时响应。 |
| `framing()` | 最终响应的分帧；其他三种为 `nullptr`。指针借用本计划，右值重载被删除。 |
| `connect_tunnel()` | 成功的 CONNECT（`2xx`）：隧道从首部之后开始。 |
| `protocol_upgrade()` | 合法的 `101` 协议切换。 |
| `close_policy()` | 自定界响应被消费后的连接生命周期。临时响应的 `allow_reuse` 只表示同一交换可以继续等待最终响应，不表示连接在最终响应之前可回池。关闭定界响应总是关闭；隧道与升级永不把连接还给 HTTP：三者都报告 `close_after_response`。 |
| `discards_content()` | 分帧为普通分帧的 `205` 响应。RFC 9110 §15.3.6 只禁止生成其内容，因此分帧界定的内容被消费后丢弃（`http1_body_decoder::discard_content()`），连接保持可复用。 |
| `request_content_signal()` | 对外部请求内容写出器的信号（`http_client_request_content_signal`，见 [`"ruvia/http_client_response_head.h"`](#api-http-client-response-head-h)）。只有 `exchange_complete` 取消待发的请求内容。收到提前的最终响应但没有该信号时，外部写出器仍须完成请求，连接才能复用（RFC 9110 §7.5），即使响应头解析器已经终止。 |

内容信号规则：

- 对端要求关闭的最终或临时响应到达时，若请求内容仍待发，给出 `exchange_complete`。临时响应的关闭条件包括 `Connection: close` 和 HTTP/1.0 携带 `Transfer-Encoding`。仅本地请求指定 `Connection: close` 不表示对端拒收正文；提前收到响应头时仍可继续已放行的上传（RFC 9110 §7.5、RFC 9112 §9.5）。
- 不要求关闭的 `100 Continue` 到达且内容仍受门控时给出 `continue_`。
- 最终响应在 Expect 仍门控内容时到达，给出 `exchange_complete`；门控已被 `100` 或有限等待释放之后，最终响应本身不取消内容（RFC 9110 §7.5），由关闭响应提供停止信号。
- 其余情形无信号。

#### 10.7.2 解析错误

协议失败以不分配的类型化值报告；资源耗尽（展开字段、存放临时描述符、生成拥有型响应时）可能抛出。交换终止不是解析错误：交换完成或失败后再调用 `parse()` 抛 `std::logic_error`，直到 `reset()`。`http1_client_response_parse_error_message()` 返回对应的静态英文诊断文本。

| 成员 | 值 | 含义 |
|---|---|---|
| `header_too_large` | 0 | 响应头超出 `max_http_header_bytes`（64 KiB）或 `max_http_header_fields`（256）。 |
| `invalid_status_line` | 1 | 版本不符合区分大小写的 `HTTP/数字.数字`，版本后缺少 SP，或状态行含裸 CR、裸 LF。接收端允许版本前有空格、版本和状态码之间有多个 SP，不接受制表符代替 SP；发送端不写前导空格，版本后只写一个 SP。 |
| `unsupported_http_version` | 2 | 版本格式正确但主版本不为 1；`HTTP/1.1` 至 `HTTP/1.9` 均按 HTTP/1.1 处理。 |
| `invalid_status_code` | 3 | 状态码不是恰好三位 ASCII 数字，或后续文本未以 SP 分隔。仅当三位数字后立即结束该行时，客户端兼容省略末尾 SP 的响应；发送端始终保留 SP。 |
| `invalid_reason_phrase` | 4 | 原因短语含非法字节（原因短语可以以 SP/HTAB 开头或结尾，不做 OWS 修剪）。 |
| `invalid_header` | 5 | 字段行语法错误，包括裸 CR、裸 LF。 |
| `invalid_connection` | 6 | `Connection` 列表畸形，或成功的 CONNECT 响应要求关闭连接。 |
| `invalid_upgrade` | 7 | `Upgrade` 列表畸形。 |
| `invalid_content_length` | 8 | 适用分帧的 `Content-Length` 非法，或超出 `std::size_t`。 |
| `conflicting_content_length` | 9 | 多个 `Content-Length` 值不一致。 |
| `invalid_transfer_encoding` | 10 | HTTP/1.1 带内容响应的 `Transfer-Encoding` 畸形，或 HTTP/1.0 响应携带不允许的传输编码（含成功的 CONNECT）。 |
| `unsupported_transfer_encoding` | 11 | 适用分帧的 `Transfer-Encoding` 含不支持的传输编码。 |
| `content_length_and_transfer_encoding` | 12 | HTTP/1.1 带内容响应同时出现语法合法的 `Content-Length` 与 `Transfer-Encoding`；优先于 `unsupported_transfer_encoding`。 |
| `invalid_protocol_switch` | 13 | 不可接受的 `101`（条件见 10.7.4）。 |

#### 10.7.3 `class http1_parsed_client_response_head` 与结果类型

`http1_parsed_client_response_head` 是一个完整响应头，只由解析器构造，仅可移动构造。

| 成员 | 说明 |
|---|---|
| `head()` | 拥有状态与字段存储的 [`http_client_response_head`](#api-http-client-response-head-h)；原始输入可在解析完成后释放。右值重载被删除。 |
| `take_head() &&` | 移出响应头。 |
| `plan()` | 本响应头的 `http1_client_response_plan`；右值重载被删除。 |

`parse()` 的单步结果：

| 结果 | `consumed_bytes()` | 含义 |
|---|---|---|
| `decode_need_input` | 0 | 响应头尚不完整。 |
| `http1_parsed_client_response_head` | 精确到 CRLF CRLF 之后的响应头字节数 | 完整响应头；sans-I/O 驱动把其余字节直接交给正文/隧道/升级路径。该结果只可移动，经持有它的左值单步 `get_if<http1_parsed_client_response_head>()` 后 `std::move(*p).take_head()` 提取。 |
| `http1_client_response_parse_failure` | 0 | 响应头被拒绝，`error()` 为 `http1_client_response_parse_error`。 |

#### 10.7.4 `class http1_client_response_parser`

每请求一个的 HTTP/1 响应头状态机。构造时消费一次成功准备的请求的拥有型交换状态（[`http1_client_exchange_state`](#api-http1-client-request-h)）。不可复制、不可移动。

| 成员 | 说明 |
|---|---|
| 构造函数 | 接管交换状态；初始请求内容阶段为完成、待发或等待 `100`。 |
| `release_request_content()` | 报告驱动在未收到 `100` 时释放了 Expect 门控（例如有限等待超时）。它只允许发送内容，不代表收到 `100`，也不表示内容已完成。发完后仍须调用 `complete_request_content()`。终止的交换不受影响。 |
| `complete_request_content()` | 在响应头仍待解析时报告请求内容已完成；返回值见 10.7.1。 |
| `parse(buffer) &` | 仅限左值解析器调用（右值重载 `= delete`）。`need_input` 之后，向同一逻辑前缀追加数据再调用；解析出一个响应头之后，删除 `consumed_bytes()`，仅在 `state()` 仍为 `active` 时提供下一响应头。分配失败直接传出，不完成也不使交换失败；回收资源后以同一响应前缀重试。终态下调用抛 `std::logic_error`；完整响应头到达但输入不是先前前缀的延伸时也抛 `std::logic_error`。 |
| `state()` | `active`：仍在等待响应头；`finished`：已解析要求关闭的临时响应、最终响应、隧道或升级响应头；`failed`：响应头被拒绝。 |
| `reset(exchange_state)` | 开始另一个已准备请求的响应侧，清空全部进度。 |

解析规则：

- 提前拒绝：状态行收到换行即校验，不等待整个响应头。出现裸 LF 或 CR 后紧跟非 LF 字节时，状态行立即报告 `invalid_status_line`，字段行立即报告 `invalid_header`（RFC 9112 §2.2）。分包处只有 CR 时继续等待下一字节。
- 状态码：`000..099` 与 `600..999` 按 `5xx` 处理（RFC 9110 §15）：`status()` 为 `500`，`received_status()` 保留原值（见 [`"ruvia/http_status.h"`](#api-http-status-h) 的 `http_received_status` 与 [`"ruvia/http_client_response_head.h"`](#api-http-client-response-head-h)）。
- 上限：任意数量的临时响应头可以先于最终响应，每个响应头各自受 `max_http_header_bytes` 与 `max_http_header_fields` 约束。临时字段描述符使用有界内联存储，需要时溢出到堆。首部校验是事务性的：只有协议校验成功后才分配拥有型响应头。
- obs-fold：响应字段区段中的 obs-fold 在字段校验前被替换为空格（状态行之后的空白不会折入原因短语）。正文 Trailer 的 obs-fold 由正文解码器以 `obs_fold_ = accept` 处理。
- 无内容响应：`1xx`、HEAD、`204`、`304` 响应在第一个空行结束，不论分帧字段如何（RFC 9112 §6.3 规则 1）；被忽略的分帧值不予解释（即使非法）。HEAD 与 `304` 的合法 `Content-Length` 作为所选表示的元数据保留，非法时只是不再提供已知长度。成功的 CONNECT 在空行处开始隧道；若响应要求 `Connection: close` 或 HTTP/1.0 响应含 `Transfer-Encoding`，则报错，不交出隧道。仅请求侧声明 `close` 不阻止交接（[RFC 9931 §8](https://www.rfc-editor.org/rfc/rfc9931.html#section-8)）。
- 带内容的最终响应分帧（HTTP/1.1）：同时有 `Content-Length` 与 `Transfer-Encoding` 报告 `content_length_and_transfer_encoding`。对支持的传输编码栈，最终编码为 `chunked` 时为 `chunked(codings)`，否则为 `close_delimited(codings)` 并关闭。`chunked, gzip` 等含非末位 `chunked` 的响应按 RFC 9112 §6.3 应由关闭定界，但本端不支持解码内层分块，返回 `unsupported_transfer_encoding`；重复 `chunked` 则为 `invalid_transfer_encoding`。没有传输编码时，`Content-Length` 给出 `known_length`，没有长度则为 `close_delimited` 并关闭（无法回池）。
- HTTP/1.0 与 `Transfer-Encoding`（RFC 9112 §6.1）：视为分帧故障并关闭连接。带内容的响应报告 `invalid_transfer_encoding`，如同时有 `Content-Length` 则优先报告 `content_length_and_transfer_encoding`，不把传输编码字节当作正文交付。HEAD/`204`/`304` 仍在首部结束处完成并关闭。临时响应在首部结束处即终止交换，不再等待最终响应或协议切换。
- 辅助字段不选择分帧：初始 `Trailer` 值是不透明的声明元数据，只受普通字段字节与大小限制，不做 Trailer 名/列表校验，不要求 chunked 分帧；声明既不承诺也不授权实际 Trailer，实际 Trailer 字段仍受其独立限制。`TE` 没有响应语义；广告型 `Upgrade` 只在协商的 `101` 切换时才要求 `Connection: Upgrade`。这些接收方规则不放宽 HTTP/1 发送方要求。
- `Connection`：除成功的 CONNECT 响应不得要求关闭外，接收方只拒绝畸形列表；它不把发送方“不得提名端到端字段”的义务误作接收方拒绝规则（RFC 9110 §7.6.1）。
- `1xx`（`101` 除外）：通常继续等待最终响应，即使请求自身带 `Connection: close`。收到不含 `keep-alive` 选项的 HTTP/1.0 临时响应后，仍处理本次交换，但最终响应不能恢复连接复用（RFC 9112 §9.3）。临时响应明确带有 `Connection: close` 或发生上述 HTTP/1.0 分帧故障时，仍交付临时响应，但须在该头结束处关闭连接，不能把后续字节当作最终响应（RFC 9112 §§6.1、9.6）。
- `101`：仅当响应为 HTTP/1.1、请求提供了 `Upgrade` 协议、请求内容已完成（`complete_request_content()` 或本来无内容）、交换未要求关闭、响应 `Connection` 列出 `upgrade` 且不含 `close`、响应 `Upgrade` 至少一个协议且全部为请求所提供时接受，结果为 `protocol_upgrade()`；否则报告 `invalid_protocol_switch`。
- 请求同时带 `Upgrade` 和 `Expect: 100-continue` 时，客户端还要求在 `101` 前实际收到 `100`。等待超时后发完内容不能替代 `100`，其他临时响应也不能替代它（[RFC 9110 §7.8](https://www.rfc-editor.org/rfc/rfc9110.html#section-7.8)）。
- `101` 选择 `connect-udp` 或 `connect-ip` 时，必须只有一行 `Upgrade` 且只选择这一个协议，并满足 Capsule Protocol 的字段限制；选中同一列表中的其他协议则按该协议处理。专用 `connect-udp` 请求只接受 `connect-udp`。普通临时响应不结束协商；这两种 MASQUE 升级请求收到非 `101` 最终响应时保留普通分帧，读完后必须关闭连接（RFC 9298 §3.3、RFC 9484 §4.3、RFC 9297 §3.2）。
- 自定义协议升级在请求或 `101` 中声明使用 Capsule 时，客户端检查请求与响应的字段限制，响应首次声明也不例外。重复、非布尔或 `?0` 的指示按未声明处理；非 `101` 拒绝响应仍按普通 HTTP 消息分帧（RFC 9297 §§3.2、3.4）。
- 最终响应的复用：请求方法为 CONNECT（被拒绝的 CONNECT 保留普通响应分帧但总是在该响应后关闭，RFC 9931 §8，绝不回池）、交换的关闭策略为 `close_after_response`、临时响应已排除复用、或最终响应在 Expect 仍门控内容时到达（服务器可能仍在读取已承诺分帧的内容，RFC 9110 §10.1.1），一律关闭。否则：响应 `Connection: close` 或 HTTP/1.0 带 `Transfer-Encoding` 时关闭；HTTP/1.1 或带 `keep-alive` 时复用；其余关闭。

示例（读取响应头并解码正文）：

```cpp
std::string input;  // 连接读缓冲
auto step = parser.parse(input);
if (auto* parsed = step.get_if<ruvia::http1_parsed_client_response_head>()) {
    const auto& plan = parsed->plan();
    input.erase(0, step.consumed_bytes());
    if (const auto* framing = plan.framing()) {
        ruvia::http1_body_decoder body(*framing, {.obs_fold_ = ruvia::http1_trailer_obs_fold::accept,
                                                  .trailer_message_ = ruvia::http1_trailer_message::response});
        if (plan.discards_content()) {
            body.discard_content();
        }
        auto head = std::move(*parsed).take_head();
        // 按 10.3 循环 decode()；连接 EOF 时调用 finish_input()
    } else if (plan.informational()) {
        if (plan.close_policy() == ruvia::http1_close_policy::close_after_response) {
            // 停止上传并关闭连接；本次交换缺少最终响应
        } else {
            // 按 request_content_signal() 处理门控，继续 parse() 下一响应头
        }
    }
}
```

## 11. HTTP/2 与多路复用共享词汇

本章的头分两类。[`"ruvia/http_multiplexed_stream.h"`](#api-http-multiplexed-stream-h) 与 [`"ruvia/http_observation.h"`](#api-http-observation-h) 无条件安装和编译：它们不依赖第三方多路复用协议库，供 HTTP/2 与 HTTP/3 引擎及未启用 HTTP/2 和 HTTP/3 的构建共用。[`"ruvia/http2_frame.h"`](#api-http2-frame-h)、[`"ruvia/http2_push.h"`](#api-http2-push-h)、[`"ruvia/http2_connection.h"`](#api-http2-connection-h) 与 [`"ruvia/http2_observation.h"`](#api-http2-observation-h) 仅在 CMake 选项 `RUVIA_ENABLE_HTTP2` 打开时安装并编译对应实现；该选项以 `PUBLIC` 编译定义 `RUVIA_ENABLE_HTTP2` 传播给 `ruvia::http` 的使用者，实现私有链接 `nghttp2`（分帧、HPACK、流状态、流量控制由 `nghttp2` 完成），`nghttp2` 类型不出现在公开头中。本章所有类型位于 `namespace ruvia`；借用、`decode_step` 与异常的跨头总则见[通用契约](#2-通用契约)。

### 11.1 [`"ruvia/http_multiplexed_stream.h"`](../ruvia-http/include/ruvia/http_multiplexed_stream.h)
<a id="api-http-multiplexed-stream-h"></a>

`http2_connection` 与 `http3_connection` 共用的流级契约：HTTP/2 错误有效值归一化 `effective_http_error(http2_error_code)`（仅 `RUVIA_ENABLE_HTTP2`）、HTTP/3 应用错误码 `http3_error_code` 及 `effective_http_error(http3_error_code)`（仅 `RUVIA_ENABLE_HTTP3`）、连接角色、提交与完成结果、两种协议共用的具体流事件类型（含服务端请求头值对象与隧道结束事件）与接收流控凭证。协议独有的枚举值只由对应协议返回。

#### 11.1.1 协议错误码、角色与提交结果

`effective_http_error()` 按参数的协议类型解释错误码，已定义的值保持不变。HTTP/2 未知码按 `internal_error` 处理（RFC 9113 §7）；HTTP/3 未知码（含保留值 `0x1f * N + 0x21`）按 `no_error` 处理（RFC 9114 §9）。同一数值不会跨协议解释。`http3_error_code` 覆盖 RFC 9114 §8.1 的 H3 码、RFC 9204 §6 的 QPACK 码与 RFC 9297 §5.2 的 `H3_DATAGRAM_ERROR`。

流关闭事件、HTTP/2 GOAWAY 和 HTTP/3 传输动作的 `received_error()` 返回原始协议枚举值（本地动作保留本端提交或检测到的值），供诊断与原样发送；`error()` 等价于 `effective_http_error(received_error())`，用于决定行为。

| 枚举值 | 数值 | 含义 |
| --- | --- | --- |
| `no_error` | `0x0100` | H3_NO_ERROR：无错误，用于优雅关闭或不再需要的流 |
| `general_protocol_error` | `0x0101` | H3_GENERAL_PROTOCOL_ERROR：无更具体码的协议违规 |
| `internal_error` | `0x0102` | H3_INTERNAL_ERROR：实现内部错误 |
| `stream_creation_error` | `0x0103` | H3_STREAM_CREATION_ERROR：对端创建了不可接受的流 |
| `closed_critical_stream` | `0x0104` | H3_CLOSED_CRITICAL_STREAM：控制流或 QPACK 流被关闭或重置 |
| `frame_unexpected` | `0x0105` | H3_FRAME_UNEXPECTED：帧在当前状态不允许 |
| `frame_error` | `0x0106` | H3_FRAME_ERROR：帧布局或大小不合法。`GOAWAY`、`CANCEL_PUSH`、`MAX_PUSH_ID` 的载荷是单个 QUIC 变长整数；声明长度不是 1、2、4、8 之一时，不等载荷到达即报错 |
| `excessive_load` | `0x0107` | H3_EXCESSIVE_LOAD：对端行为造成过量负载 |
| `id_error` | `0x0108` | H3_ID_ERROR：流 ID 或推送 ID 使用不当 |
| `settings_error` | `0x0109` | H3_SETTINGS_ERROR：SETTINGS 载荷错误 |
| `missing_settings` | `0x010a` | H3_MISSING_SETTINGS：控制流首帧不是 SETTINGS |
| `request_rejected` | `0x010b` | H3_REQUEST_REJECTED：服务端未处理该请求，可安全重试 |
| `request_cancelled` | `0x010c` | H3_REQUEST_CANCELLED：请求或响应被取消 |
| `request_incomplete` | `0x010d` | H3_REQUEST_INCOMPLETE：客户端流在请求完整前终止 |
| `message_error` | `0x010e` | H3_MESSAGE_ERROR：消息畸形（RFC 9114 §4.1.2） |
| `connect_error` | `0x010f` | H3_CONNECT_ERROR：CONNECT 隧道的 TCP 连接被重置或异常关闭 |
| `version_fallback` | `0x0110` | H3_VERSION_FALLBACK：请求应改用 HTTP/1.1 |
| `qpack_decompression_failed` | `0x0200` | QPACK_DECOMPRESSION_FAILED：字段节无法解压 |
| `qpack_encoder_stream_error` | `0x0201` | QPACK_ENCODER_STREAM_ERROR：编码器流指令错误 |
| `qpack_decoder_stream_error` | `0x0202` | QPACK_DECODER_STREAM_ERROR：解码器流指令错误 |
| `datagram_error` | `0x33` | H3_DATAGRAM_ERROR（RFC 9297 §5.2）：HTTP Datagram 畸形，或未协商时收到 |

`http_connection_role`：

| 值 | 含义 |
| --- | --- |
| `client` | 客户端连接：发起请求流、接收响应 |
| `server` | 服务端连接：接收请求流、提交响应 |

流标识 `http_stream_id`、流结束意图枚举 `http_stream_end` 与谓词 `http_stream_ends(value)` 定义于本头公开包含的 [`"ruvia/http_protocol.h"`](#api-http-protocol-h)（见 4.10.4）。

`http_submit_status`（请求头与控制类提交的结果；未 `accepted` 的提交不发出任何帧）：

| 值 | 协议 | 含义 |
| --- | --- | --- |
| `accepted` | 共有 | 已提交，编码结果进入输出队列 |
| `closed` | 共有 | 预期内的竞态：流已复位或连接已失败；对新请求还表示连接不再接纳新流（对端 GOAWAY 或流标识耗尽） |
| `invalid_state` | 共有 | 角色或流状态无法接受该请求；不产生输出 |
| `invalid_message` | 共有 | 协议无法承载的消息或超出字段节上限；单独返回，使转发对端数据的调用方能作答 |
| `peer_capability_unavailable` | 共有 | 对端 SETTINGS 未启用该特性 |
| `peer_settings_pending` | 仅 HTTP/3 | 操作依赖尚未到达的对端 SETTINGS（RFC 9114 §7.2.4）；待 `peer_settings()` 报告后重试 |
| `backpressured` | 仅 HTTP/3 | `submit_origin_advertisement()` 发现控制流输出预算已满；确认释放后重试 |
| `peer_stream_limit_reached` | 仅 HTTP/2 | 新请求或请求流的 `PRIORITY_UPDATE` 超过对端 `SETTINGS_MAX_CONCURRENT_STREAMS`（RFC 9113 §5.1.2、RFC 9218 §7.1）；额度释放后重试 |
| `local_stream_capacity_reached` | 仅 HTTP/2 | `submit_request_head()` 发现本端固定流容量已占满；请求流关闭后重试 |

`http_finish_status`（结束发送半边的结果）：

| 值 | 协议 | 含义 |
| --- | --- | --- |
| `accepted` | 共有 | 已结束发送半边 |
| `expectation_pending` | 共有 | 请求内容在等待 `100 (Continue)` 或 `release_request_content()`，暂不能结束发送半边 |
| `closed` | 共有 | 流已消失、被复位或其发送半边已放弃 |
| `invalid_message` | 共有 | 已提交 DATA 未达声明的 `Content-Length`，或 Trailer 节无法发送；状态不变，流保持打开 |
| `backpressured` | 仅 HTTP/2 | 空 Trailer 节以空 DATA 帧结束流，只在连接与流的发送窗口均为正时发送（RFC 9113 §6.9）；状态不变，窗口打开后重试 |

`http_data_submit_status` / `http_data_submit_result`：`consumed_bytes_` 是本次被复制进已序列化 DATA 的前缀长度；未消费后缀仍归调用方所有，引擎不保留任何输入视图。

| 值 | 协议 | 含义 |
| --- | --- | --- |
| `complete` | 共有 | 整个输入已被消费（不表示已写到 socket） |
| `backpressured` | 共有 | 只有 `consumed_bytes_`（可为 0）字节容纳进发送窗口或输出预算；调用方保存其余部分并重试 |
| `expectation_pending` | 共有 | 请求内容在等待 `100 (Continue)` 或 `release_request_content()`（同时适用于 HTTP/2 与 HTTP/3）；消费 0 字节 |
| `closed` | 共有 | 流已消失或发送半边已放弃；消费 0 字节 |
| `invalid_message` | 共有 | 输入会超出声明的 `Content-Length`，或在不足该长度时结束流；什么都未消费 |

两个连接的响应头提交均返回 `tl::expected<T, http_response_head_error>`（[错误枚举](#api-http-response-head-error-h)）。临时响应和接受 CONNECT 的成功值为 `void`；缓冲、流式响应和 WebSocket 握手分别返回实际提交的写入计划、流式提交计划和协商结果。缓冲和流式响应都从流中取得请求方法，调用方不传计划。例如，HEAD 的缓冲写入计划可以有非零 `content_length()`，但 `send_body()` 为 `false`，不能再提交 DATA。

扩展 CONNECT 的 `connect-udp` 和 `connect-ip` 自带 HTTP Datagram 语义，要求非空 `:authority`，且 `:path` 须以 `/` 开头。即使使用自定义方案，也不能只给查询串（RFC 9298 §§2、3.4，RFC 9484 §§3、4.4）。其他扩展可在请求或成功响应中以单个 `Capsule-Protocol: ?1` 声明；重复、非布尔或 `?0` 视为未声明。普通 CONNECT 与 WebSocket 不因该字段启用数据报。使用 Capsule Protocol 的请求和成功响应均禁止 `Content-Length`（包括零）、`Content-Type`、`Transfer-Encoding`，成功响应不得为 `204`、`205` 或 `206`（RFC 9297 §§3.2、3.4）。

HTTP/3 客户端发送未声明 Capsule 的自定义扩展 CONNECT 后，若数据报先于最终响应到达，客户端丢弃该载荷，但不再把请求视为可重试的未处理请求。`1xx` 不结束协商；若最终响应未确认支持数据报，仅以 `H3_DATAGRAM_ERROR` 终止该流。

请求头、推送承诺、响应头（含 1xx、CONNECT 与 WebSocket）和两方向的非空 Trailer 均按提交时的有效字段节上限校验。每个字段计未压缩的名称和值的字节数另加 32，包括伪首部和实际生成的字段。恰好达到上限可提交；超限返回 `invalid_message`，不占用新流号、不提交字段节、不关闭发送半边，可缩减字段后重试。

提交请求或响应头时还检查 `max_http_header_fields`：请求按接收方生成的普通字段计数，包含推导出的 `Host`，非空 `Cookie` 合并后只算一条；响应按实际发出的普通字段计数，包含生成的 `Date`、`Content-Length` 和协商字段。伪首部只计入协议字节预算。超出字段数上限的提交返回 `invalid_message`，不打开流或提交响应头。

两个引擎的对应入口：

| 类型 | HTTP/2 入口（[`"ruvia/http2_connection.h"`](#api-http2-connection-h)） | HTTP/3 入口（[`"ruvia/http3_connection.h"`](#api-http3-connection-h)） |
| --- | --- | --- |
| [`http_stream_id`](#api-http-protocol-h)（[`"ruvia/http_protocol.h"`](#api-http-protocol-h)） | 全部流 API 均使用 `std::uint64_t` | 全部流 API 均使用 `std::uint64_t` |
| `http_connection_role` | `role()` | `role()` |
| [`http_request_head_view`](#api-http-request-head-view-h) | 客户端 `submit_request_head(request)`（流号由 HTTP/2 分配，返回 `tl::expected<http_stream_id, http_submit_status>`）；服务端 `submit_push_request()` | 客户端 `submit_request_head(stream_id, request)`（流号由 QUIC 分配） |
| `http_submit_status` | 请求头失败分支、reset、PING、SETTINGS、ORIGIN/ALTSVC、PRIORITY_UPDATE、`begin_drain()` / `finish_drain()` | 请求头、ORIGIN、PRIORITY_UPDATE、`begin_drain()` / `finish_drain()` |
| `http_stream_end` / `http_stream_ends`（[`"ruvia/http_protocol.h"`](#api-http-protocol-h)） | `submit_data()` 携带 `END_STREAM` 意图 | `submit_data()` / `read_stream()` 携带 `FIN` 意图 |
| `http_data_submit_result` | `submit_data(id, bytes, end_stream, max_payload_bytes)` | `submit_data(id, bytes, end_stream)` |
| `http_finish_status` | `finish_request()`、`finish_response()`、`finish_stream()` | 同名方法 |
| [`http_response_head_error`](#api-http-response-head-error-h)（[`"ruvia/http_response_head_error.h"`](#api-http-response-head-error-h)） | 响应头、WebSocket 握手响应、推送响应提交的失败分支（HTTP/1 响应头规划/写出同样共用此枚举） | 响应头与 WebSocket 握手响应提交的失败分支 |
| 共享流事件（11.1.3） | `http_stream_*_event` | `http_stream_*_event` |

#### 11.1.2 `class http_received_data_credit`

一个事件 DATA 载荷的接收流控凭证（RFC 9113 §6.9、RFC 9000 §4.1）。凭证是线性的，只有一条归还路径：

- 析构：销毁仍有效的凭证时，把其精确字节数无异常地归还签发连接；连接据此扩大接收窗口并按需发送连接级与流级窗口更新。消费者应持有凭证直到这些字节被真正消费，从而形成精确背压。
- 生命周期：凭证保活其归还目标，可比签发连接（门面对象）长寿；归还到已不存在的流或连接时被丢弃。凭证不能经其他连接归还。
- 移动：只可移动构造，移动后源对象无效；复制与赋值均被删除（避免重复或丢失记账）。
- `merge(other)`：合并同一连接同一流的凭证，不归还任何字节；成功时消耗 `other`。`other` 无效或属于不同连接/流时抛 `std::logic_error`，字节数溢出时抛 `std::overflow_error`。
- `valid()`：持有归还目标且字节数非零时为 `true`。

凭证的归还目标采用非原子引用计数，凭证只能在签发连接所在的工作线程上移动、合并与销毁。

#### 11.1.3 共享流事件

这些具体流事件只由流引擎构造（构造函数不公开），`http2_connection` 与 `http3_connection` 共用同一组事件类型并携带 [`http_stream_id`](#api-http-protocol-h)（`std::uint64_t`）。所有 `const&&` 视图访问器均 `= delete`。

- `http_request_pseudo_header`：记录 HTTP/2 与 HTTP/3 线上伪首部解码顺序（`method`、`scheme`、`authority`、`path`、`protocol`）。
- `http_stream_request_view`：经 `http_stream_request_head_event::request_view()` 取得的伪首部借用视图（`method_`、`scheme_`、`path_`、`authority_`、`protocol_` 与 `pseudo_header_order_`）。`pseudo_header_order_` 在 HTTP/2（RFC 9113 §8.3）与 HTTP/3（RFC 9114 §4.3.1）入站请求中均记录线上实际出现的伪首部顺序（不补入由 `Host` 推导的 authority）；仅在本地合成的 HTTP/2 推送请求中为空。
- `http_stream_request_snapshot`：服务端请求头的状态快照。HTTP/2 与 HTTP/3 都在 `next_event()` 取出请求头时按接收进度刷新 `content_`：若声明的正文已收齐或正文已结束，返回 `no_content`，`expectation_plan()` 不再建议发送 `100 Continue`（RFC 9110 §10.1.1）。这不跳过已排队的 DATA 或 Trailer。`declared_content_length_` 保存声明的 `Content-Length`（`std::optional<std::uint64_t>`）；`priority_update_` 保存最近一次合法的 RFC 9218 `PRIORITY_UPDATE` 字段；`body_open_` 表示初始 HEADERS 是否打开普通消息正文，`connect_pending_` 表示 CONNECT / Extended CONNECT 等待接受或拒绝，`initial_end_stream_` 保存初始 HEADERS 的 `END_STREAM` / `FIN` 位（含 CONNECT）。这些初始标志不随后续帧改变。

| 事件类型 | 成员与语义 |
| --- | --- |
| `http_stream_request_head_event` | 服务端请求头或 HTTP/2 推送请求（RFC 9113 §8.3、RFC 9114 §4.3.1）。事件独立拥有已校验字段，不依赖连接。仅可移动构造，`optional` 用 `emplace` 重建。移动或销毁事件会使其视图、引用及 `build_request()` 结果失效。 |
| 请求头视图 | `authority()` 缺少 `:authority` 时回退到 `Host`。`connect()` 包含标准和扩展 CONNECT；`connect_protocol()` 仅对扩展 CONNECT 返回规范化的 `:protocol`。`stream_ended()` 即 `snapshot().initial_end_stream_`；`early_data()` 标识实际来自 HTTP/3 0-RTT 的请求头。 |
| `build_request(body = {})` | 返回的 [`http_request`](#api-http-request-h) 借用事件和正文（`borrowed_text` 或 `borrowed_bytes`），拒绝临时所有者。移后空事件抛 `std::logic_error`。`expectation_plan(policy)` 生成 [Expect 处理计划](#api-http-request-expectation-h)。 |
| `http_stream_informational_head_event` | 客户端：一个 1xx 响应头。`head()` 借用事件；`take_head() &&` 移出 [`http_client_response_head`](#api-http-client-response-head-h)。`request_content_signal()` 在以 `Expect: 100-continue` 提交的请求收到首个 `100 (Continue)` 时为 `continue_`，否则为空 |
| `http_stream_response_head_event` | 客户端：最终响应头。字段为已校验的常规字段；头内保留原始三位状态码（`received_status()`），`status()` 按 RFC 9110 §15 处理（600..999 视作 500）。`request_content_signal()` 在请求内容仍等待 `100 (Continue)` 时到达最终头则为 `exchange_complete`。`stream_ended()`：HEADERS 帧本身结束了流，之后没有内容或隧道 DATA；该值在发布时固定，之后结束流的帧不会设置它 |
| `http_stream_data_event` | 一条流的 DATA 载荷，HTTP/2 与 HTTP/3 均经运行期 `kind()` 区分正文（`message`）与 CONNECT 隧道字节（`tunnel`）。`bytes()` / `text()` 默认借用产生该事件的引擎输入，开启 `http3_codec_options::own_data_events_` 时拥有字节；`take_bytes() &&` / `take_text() &&` 提取内容。凭证仅经右值 `std::move(ev).take_credit()` 移出（左值 `take_credit() & = delete`）；移动赋值会归还目标对象中未取走的凭证 |
| `http_stream_message_end_event` | 对端正常结束普通请求或响应消息的发送半边（不含 CONNECT 隧道，隧道结束由 `http_stream_tunnel_end_event` 独立发布）。`trailers()` 返回 `const http_header_block&` 形式的结束前 Trailer 节，无则为空，字段名小写（RFC 9113 §8.2.2、RFC 9114 §4.2）。客户端收到的是已校验字段，且 RFC 9110 §6.5.1 禁止出现在响应 Trailer 中的字段已被丢弃；服务端可通过 `take_validated_trailers() &&` 移出预校验且已计费的 [`http_validated_request_trailers`](#api-http-request-h) 交 `http_request_trailers::adopt_validated()`，或经 `take_trailers() &&` 移出原始字段块交 `http_request_trailers::append_received()`。引用借用事件，事件移动、销毁或移出后失效。`content_semantics()` 见下表 |
| `http_stream_tunnel_end_event` | 对端以 `END_STREAM` / `FIN` 正常结束已建立隧道的发送半边。若 FIN 先于服务端决定到达，仅在接受后、所有先到的隧道 DATA 之后发布一次；拒绝或中断不产生此事件。`stream_id()` 返回流号 |
| `http_stream_closed_event<error_type>` | **仅在流异常中止时发布**（复位、停止发送、对端 GOAWAY 排除）。`error_type` 由连接确定为 `http2_error_code` 或 `http3_error_code`；`received_error()` 保留原始值，`error()` 给出有效值，`source()` 指明中止发起端。错误码可为 `NO_ERROR` / `H3_NO_ERROR`，不代表流以 FIN 正常完成。正常 FIN / END_STREAM 完成或已报告为 request-unprocessed 的流不发布此事件。此后不再有事件指名该流 |
| `http_stream_request_unprocessed_event` | 仅客户端：对端报告本端打开的请求未被处理，可以重试（RFC 9113 §8.7，RFC 9114 §4.1.1 与 §5.2）。排除该流的 GOAWAY 事件之后或收到流级拒绝（`RST_STREAM(REFUSED_STREAM)`、`H3_REQUEST_REJECTED`）时才可能发布。开始接收响应 HEADERS（含 `1xx`）、收到 HTTP/2 关联推送承诺或有效流级 ALTSVC、收到 HTTP/3 有效关联 Datagram 后均不发布。流级拒绝本身不关闭连接；发布此事件后不再有该流的消息事件或关闭事件。 |

| 枚举值 | 含义 |
| --- | --- |
| `http_stream_data_kind::message` | 请求或响应消息内容 |
| `http_stream_data_kind::tunnel` | HTTP/2 与 HTTP/3 共用的 CONNECT / Extended CONNECT 隧道字节（含服务端接受或拒绝隧道之前收到的乐观 DATA） |
| `http_message_content_semantics::content` | 完成的消息携带内容语义 |
| `http_message_content_semantics::metadata_only` | 响应的 `Content-Length` 描述了它并不携带的表示（HEAD 响应、204、304），不应用内容解码 |
| `http_stream_close_source::local` | 本端：引擎检测到的流错误或本端主动 reset |
| `http_stream_close_source::peer` | 对端复位或停止了该流 |
| `http_stream_close_source::peer_goaway` | 仅 HTTP/2：对端 GOAWAY 排除了服务端发起流（RFC 9113 §6.8） |

**入站消息边界**：HTTP/2 中，在最终响应头前收到 DATA（包括空帧或仅有填充的帧）是流级 `PROTOCOL_ERROR`。HTTP/2 与 HTTP/3 都只允许在请求首部中使用 `TE: trailers`，不得放在尾部。`204` 和 `304` 响应不能带尾部区段（RFC 9110 §§15.3.5、15.4.5）。这些错误中止相应流，不发布正常消息结束事件。

**CONNECT 的双向收发**（HTTP/2 与 HTTP/3）：

- 客户端等待 2xx 时不能提交非空 DATA，但可用 `finish_stream()`、不带 Trailer 的 `finish_request()` 或空的 `submit_data(..., end_stream)` 结束发送半边。2xx 不会重新打开已结束的半边。普通 CONNECT 收到非 2xx 最终响应时，若发送半边仍开着，引擎自动提交空 FIN；HTTP/2 的空 DATA 仍受发送窗口限制，在实际发出 `END_STREAM` 前该流仍占并发额度（RFC 9113 §§5.1.2、6.9）。
- `connect-udp` 和 `connect-ip` 例外：非 2xx 最终响应头仍会交付，但客户端随即中止该请求，不继续读取拒绝正文。HTTP/2 使用 `CANCEL`，HTTP/3 仅对仍开放的方向使用 `H3_REQUEST_CANCELLED`（RFC 9298 §§3.1、3.5，RFC 9484 §§4.1、4.5）。单独声明 `Capsule-Protocol: ?1` 的其他扩展不受此规则影响。
- 服务端用 `submit_connect_response_head()` 或 `submit_websocket_handshake()` 接受，用普通最终响应头拒绝。决定前的乐观 DATA 以 `kind() == tunnel` 交付；持有其额度凭证直到消费或丢弃。拒绝后新到的 DATA 直接丢弃并归还额度。正常 FIN 只结束一个方向，另一方向仍可发送。
- CONNECT 请求和已建立隧道均不能携带 Trailer；未中止的非 2xx 响应按普通消息处理。WebSocket 引导不接受没有隧道数据的提前 FIN；若 FIN 前已收到隧道 DATA（例如关闭帧），仍可完成握手并按顺序读取这些事件。

#### 11.1.4 排空状态词汇

HTTP/2 与 HTTP/3 共用以下排空状态。主动排空、收到对端 GOAWAY 和提交最终 GOAWAY 分别记录，连接错误不抹去已发生的事实。自动回送最终 GOAWAY 不等同于本端主动排空；此后显式请求排空仍会设置 `local_draining()`，但不会重复发送最终 GOAWAY。

| 查询 | 含义 |
| --- | --- |
| `local_draining()` | 本端开始了自身排空（`begin_drain()` / `finish_drain()`） |
| `peer_draining()` | 收到了合法的对端 GOAWAY |
| `draining()` | `local_draining() \|\| peer_draining()` |
| `drain_final()` | 本端最终 GOAWAY 已排队（`finish_drain()`、客户端 `begin_drain()` 或 HTTP/2 服务端往返完成）**或**收到合法对端 GOAWAY；不再接纳新的对端流 |
| `drained()` | `drain_final()` 且排空完成；各版本还需满足各自的 [HTTP/2](#api-http2-connection-h) / [HTTP/3](#api-http3-connection-h) 条件 |

### 11.2 [`"ruvia/http2_frame.h"`](../ruvia-http/include/ruvia/http2_frame.h)
<a id="api-http2-frame-h"></a>

HTTP/2 帧层词汇：连接前言、帧头常量与编解码、帧类型/错误码/设置标识枚举，以及明文监听器上的前言探测。仅在 `RUVIA_ENABLE_HTTP2` 开启时安装并编译（全头以 `#ifdef RUVIA_ENABLE_HTTP2` 保护），全部为 `constexpr` / `inline` 定义，不依赖 `nghttp2`。

#### 11.2.1 常量与枚举

| 常量 | 含义 |
| --- | --- |
| `http2_client_preface` | 客户端连接前言（RFC 9113 §3.4），24 字节 |
| `http2_frame_header_bytes` | 帧头长度 9 字节（RFC 9113 §4.1） |
| `http2_default_max_frame_size` | `SETTINGS_MAX_FRAME_SIZE` 初始值 16384 |
| `http2_max_frame_size` | 帧载荷长度上限 2^24-1 |

`http2_frame_type`（线上帧类型码）：

| 值 | 码 | 含义 |
| --- | --- | --- |
| `data` | 0x0 | DATA（RFC 9113 §6.1） |
| `headers` | 0x1 | HEADERS（§6.2） |
| `priority` | 0x2 | PRIORITY（§6.3，已弃用） |
| `rst_stream` | 0x3 | RST_STREAM（§6.4） |
| `settings` | 0x4 | SETTINGS（§6.5） |
| `push_promise` | 0x5 | PUSH_PROMISE（§6.6） |
| `ping` | 0x6 | PING（§6.7） |
| `goaway` | 0x7 | GOAWAY（§6.8） |
| `window_update` | 0x8 | WINDOW_UPDATE（§6.9） |
| `continuation` | 0x9 | CONTINUATION（§6.10） |
| `alternative_service` | 0xa | ALTSVC（RFC 7838 §4） |
| `origin` | 0xc | ORIGIN（RFC 8336） |
| `priority_update` | 0x10 | PRIORITY_UPDATE（RFC 9218 §7.1） |

`http2_error_code`（RFC 9113 §7 错误码）：

| 值 | 码 | 含义 |
| --- | --- | --- |
| `no_error` | 0x0 | 无错误（正常关闭、优雅 GOAWAY） |
| `protocol_error` | 0x1 | 未指明的协议错误 |
| `internal_error` | 0x2 | 实现内部错误 |
| `flow_control_error` | 0x3 | 违反流量控制 |
| `settings_timeout` | 0x4 | SETTINGS 未及时确认 |
| `stream_closed` | 0x5 | 流半关闭后收到帧 |
| `frame_size_error` | 0x6 | 帧大小非法 |
| `refused_stream` | 0x7 | 流在处理前被拒绝，可重试 |
| `cancel` | 0x8 | 流不再需要 |
| `compression_error` | 0x9 | 无法维持字段压缩上下文 |
| `connect_error` | 0xa | CONNECT 建立的连接被复位或异常关闭 |
| `enhance_your_calm` | 0xb | 对端行为可能产生过量负载 |
| `inadequate_security` | 0xc | 传输层安全属性不满足最低要求 |
| `http11_required` | 0xd | 要求改用 HTTP/1.1 |

`http2_setting_id`（SETTINGS 参数标识）：

| 值 | 码 | 含义 |
| --- | --- | --- |
| `header_table_size` | 0x1 | HPACK 动态表上限（RFC 9113 §6.5.2） |
| `enable_push` | 0x2 | 是否允许服务端推送 |
| `max_concurrent_streams` | 0x3 | 最大并发流数 |
| `initial_window_size` | 0x4 | 流级初始发送窗口 |
| `max_frame_size` | 0x5 | 最大帧载荷 |
| `max_header_list_size` | 0x6 | 字段列表大小建议上限 |
| `enable_connect_protocol` | 0x8 | Extended CONNECT（RFC 8441 §3） |
| `no_rfc7540_priorities` | 0x9 | 停用 RFC 7540 优先级（RFC 9218 §2.1） |

#### 11.2.2 帧头编解码

- `http2_frame_header`：解码后的 9 字节帧头。`type_` 保留原始类型字节（可为未知扩展类型），不强制转换为 `http2_frame_type`。
- `parse_http2_frame_header()`：读取 `bytes_value` 的前 9 字节（RFC 9113 §4.1），不足 9 字节返回 `std::nullopt`；流标识的保留位被忽略。只解析，不校验长度上限或类型语义，不消费输入。
- `encode_http2_frame_header()`：把帧头写入 `output` 的前 9 字节并返回 `true`；`output` 不足 9 字节、`length > http2_max_frame_size` 或 `stream_id > 0x7fffffff` 时返回 `false` 且不写入。

#### 11.2.3 明文前言探测

在明文监听器上、HTTP/1 解析之前对已到达字节分类（prior-knowledge h2c）：

| 值 | 条件与含义 |
| --- | --- |
| `http1` | 输入为空，或既不是前言前缀也不以 `"PRI "` 开头：按 HTTP/1 处理 |
| `need_input` | 输入是 `http2_client_preface` 的真前缀：需要更多字节 |
| `complete_preface` | 输入以完整前言开头：按 HTTP/2 处理 |
| `drop_connection` | 以 `"PRI "` 开头但不可能成为前言：应丢弃连接 |

不消费输入；调用方在 `complete_preface` 后把包括前言在内的全部字节交给 HTTP/2 引擎。

### 11.3 [`"ruvia/http2_push.h"`](../ruvia-http/include/ruvia/http2_push.h)
<a id="api-http2-push-h"></a>

服务端推送（RFC 9113 §8.4）的共享值类型：客户端收到的 PUSH_PROMISE 承诺请求与事件（服务端推送提交复用 [`http_submit_status`](#api-http-multiplexed-stream-h)）。仅 `RUVIA_ENABLE_HTTP2`。

#### 11.3.1 类型

- `http2_push_request`：脱离 `feed()` 输入、自行拥有解码字节的承诺请求元数据（`:method`、`:scheme`、`:authority`、`:path` 与常规字段）；只可移动构造。服务端提交的承诺请求则以 [`http_request_head_view`](#api-http-request-head-view-h) 描述。接受承诺不建立传输权威：驱动在消费推送响应前，必须用其已认证连接校验 URI 源站。
- `http2_push_promise_event`：客户端收到的 PUSH_PROMISE，经 `http2_event::push_promise()` 取得；`associated_stream_id_` 为关联请求流，`promised_stream_id_` 为承诺流，其响应随后以普通响应事件在承诺流上发布。两个流号字段没有默认初始化值。

### 11.4 [`"ruvia/http2_connection.h"`](../ruvia-http/include/ruvia/http2_connection.h)
<a id="api-http2-connection-h"></a>

符合 RFC 9113 / RFC 7541 / RFC 8441 的 Sans-I/O HTTP/2 客户端与服务端连接状态机。仅 `RUVIA_ENABLE_HTTP2`。每个连接持有一个 `nghttp2` 会话：分帧、HPACK、流状态、流量控制及 SETTINGS/PING/GOAWAY 处理由 `nghttp2` 完成；本头负责 HTTP 消息语义（字段校验、内容长度、CONNECT/隧道阶段）、流控凭证与防滥用预算。

#### 11.4.1 状态、设置与输出类型

`http2_stream_receive_status`（`stream_receive_status()` 的只读接收侧状态，不暴露流存储）：

| 值 | 含义 |
| --- | --- |
| `open` | 接收半边仍打开 |
| `ended` | 已收到 END_STREAM，接收状态仍保留（例如还有未归还的 DATA 信用）。若 HEADERS 尚待 CONTINUATION，接收状态已为 `ended`，但需收齐字段块才发布消息结束事件；此间不会因本端发送完成而提前释放并发额度（RFC 9113 §§5.1、6.2） |
| `closed` | 接收状态已释放、流已复位或不存在 |

- `http_request_pseudo_header`、`http_stream_request_view`、`http_stream_request_snapshot`、`http_stream_request_head_event` 与 `http_stream_tunnel_end_event` 定义于 [`"ruvia/http_multiplexed_stream.h"`](#api-http-multiplexed-stream-h)（由本头公开包含）。
- `http2_setting_entry`、`http2_received_priority` 定义于 [`"ruvia/http2_observation.h"`](#api-http2-observation-h)（由本头公开包含）。
- `http2_received_settings`：`received_settings` 事件的载荷，即一个已应用的非 ACK SETTINGS 帧中经 `nghttp2` 解码的条目。重复的已知 ID 合并为一项（取最后的值，位置为首次出现处），未知 ID 按线上顺序保留；同一帧先降低后升高 `HEADER_TABLE_SIZE` 时，末尾另附一项携带其中的最小值（RFC 7541 §4.2 要求编码器先确认该最小值）。超过 `max_frame_entries`（`http2_max_frame_settings_entries = 32`）项的 SETTINGS 帧本身以 `GOAWAY(ENHANCE_YOUR_CALM)` 结束连接，因此事件以 `max_entries`（33）项定长数组内联保存，不分配内存，也不借用 `feed()` 输入。`size()` 返回条目数；`at(index)` 越界抛 `std::out_of_range`。
  - 合并只影响观察结果。按线序校验每个设置值，包括同帧内被后项覆盖的值。非法设置触发 `PROTOCOL_ERROR`；`INITIAL_WINDOW_SIZE` 超限或导致流窗口暂时超过 `2^31 - 1` 时触发 `FLOW_CONTROL_ERROR`。出错的帧不确认（RFC 9113 §§6.5.2、6.5.3、6.9.2）。
- `http2_received_window_update`：`received_window_update` 事件载荷，连接实际应用的 WINDOW_UPDATE（stream 0 或存活流）。
- `http2_peer_settings`：对端最近一个 SETTINGS 帧之后生效、约束本端提交的值（RFC 9113 §6.5.2）。`enable_connect_protocol_` 仅在客户端反映服务端通告，服务端读取恒为 `false`（RFC 8441 §3）；`enable_push_` 仅在服务端反映客户端许可，客户端读取恒为 `false`。`no_rfc7540_priorities_` 对应 RFC 9218 §2.1。`max_header_list_size_` 是对端接收的字段列表上限，未通告时以 `0xffffffffU` 表示无限制。原始 SETTINGS 帧事件不受方向折算影响，关闭帧元数据事件不影响快照更新。
- `http2_send_window_state`：存活流的发送流控只读观察；`available_` 为连接窗口与流窗口的较小者，下限截断为 0。
- `http2_feed_status`（`feed()` 对每段输入采取全有或全无的所有权）：

| 值 | 含义 |
| --- | --- |
| `events_pending` | 事件队列尚未取空；本段输入一个字节也未消费，调用方先 `next_event()` 取空后重新提交同一段 |
| `accepted` | 整段输入已消费；不完整的尾帧由 `nghttp2` 自行缓存，所以也覆盖部分帧输入，不存在“需要更多输入”结果 |
| `protocol_failure` | 连接处于致命错误：调用前已失败（此时直接返回），或本段输入导致失败；`connection_error()` 报告错误码 |

- `http2_output_batch_status` / `http2_output_batch_result`：`drained` 表示本次向 `output` 追加了 `bytes_` 字节，`empty` 表示无待写输出（`bytes_` 为 0）。
- `http2_data_output_observer`：`drain_output_batch()` 的 DATA 观察回调 `void(void* context, http_stream_id stream_id, std::size_t payload_bytes) noexcept`。**回调三要素**：仅在单次 `drain_output_batch()` 调用栈内借用 `observer` 与 `observer_context`（连接不留存）；在本批输出游标已按帧边界提交之后，在当前调用线程同步对本批取出的每段 DATA 载荷调用一次，用于 socket 写完成记账；`noexcept` 不得抛异常，但**不同于 `feed()` 观察器**，允许在回调内继续调用本连接的 `submit_*` 或 `drain_output_batch()`（新排队的帧不计入本批）。
- HTTP/2 和 HTTP/3 的 `submit_data()` 使用 [`http_stream_end`](#api-http-protocol-h) 指定是否结束发送。非法枚举值抛 `std::invalid_argument`，不消费输入，也不结束流。

#### 11.4.2 帧与字段观察

`http2_frame_metadata`、`http2_field_metadata`、`http2_observers` 与 `http2_fingerprint_collector` 定义于 [`"ruvia/http2_observation.h"`](#api-http2-observation-h)（由本头公开包含），详细契约见 [11.5](#api-http2-observation-h)。两种角色均通过 `observers_` 配置观察器；HPACK 与 QPACK 共用 [`http_field_observation_phase`](#api-http-observation-h) 与 [`http_field_section`](#api-http-observation-h)。

#### 11.4.3 事件类型

共享流事件的语义见 [`"ruvia/http_multiplexed_stream.h"`](#api-http-multiplexed-stream-h)；消息 DATA 与隧道 DATA 均经 `data()` 发布为 `http_stream_data_event`，按 `kind()`（`message` / `tunnel`）区分。HTTP/2 补充语义与专有事件：

- `request_head()`（[`http_stream_request_head_event`](#api-http-multiplexed-stream-h)）：已验证的 HTTP/2 服务端请求头（RFC 9113 §8.3）。`next_event()` 取出时刷新 `content()` / `snapshot().content_` 以反映同一批次输入中已收齐内容的 `no_content` 态；`pseudo_header_order()` / `request_view().pseudo_header_order_` 保留线上伪首部解码顺序（本地合成推送请求为空）；`snapshot().priority_update_` 含流打开前针对空闲流收到的合法 `PRIORITY_UPDATE`。
- `tunnel_end()`（[`http_stream_tunnel_end_event`](#api-http-multiplexed-stream-h)）：服务端已建立隧道的接收方向结束（对端 `END_STREAM`）；在 2xx 接受之后、所有先到达的 `kind() == tunnel` 的 `data` 事件之后发布。
- `http2_goaway_event`：对端 GOAWAY（RFC 9113 §6.8）：`last_stream_id()` 为其已处理或可能仍处理的最后流号。`received_error()` 保留帧中的原始码，`error()` 将未知码解释为 `internal_error`。编号更高且没有处理迹象的请求流随后以 request-unprocessed 事件报告。若截止流号排除了已有响应 HEADERS、关联推送承诺或有效流级 ALTSVC 的请求，客户端按连接级 `PROTOCOL_ERROR` 处理，不据此通知重试。已退役请求以及本端取消后才到达的在途响应 HEADERS 也计入判断。
- `http2_event`：`next_event()` 产出的单一事件，只可移动构造。每个访问器在事件为该种类时返回指向内部值的指针，否则返回 `nullptr`；指针借用事件对象。部分访问器有非 const `&` 重载以便移出对象或取凭证（如 `std::move(*ev->data()).take_credit()`、`std::move(*ev->response_head()).take_head()`、`std::move(*ev->request_head())`）。`const&&` 重载均被删除。

| 访问器 | 事件 |
| --- | --- |
| `informational_head()` | 客户端 1xx 响应头（`http_stream_informational_head_event`） |
| `request_head()` | 服务端请求头值对象（[`http_stream_request_head_event`](#api-http-multiplexed-stream-h)，含服务端推送请求以外的全部入站请求） |
| `response_head()` | 客户端最终响应头（`http_stream_response_head_event`，含推送流的响应） |
| `data()` | 消息 DATA 或 CONNECT 隧道 DATA（`http_stream_data_event`，按 `kind()` 区分，带接收凭证） |
| `message_end()` | 普通消息正常结束与 Trailer（`http_stream_message_end_event`） |
| `tunnel_end()` | 隧道接收方向结束（[`http_stream_tunnel_end_event`](#api-http-multiplexed-stream-h)） |
| `stream_closed()` | 流异常中止（`http2_event::stream_closed_type`，即 `http_stream_closed_event<http2_error_code>`，错误码与来源恒有值） |
| `request_unprocessed()` | 客户端请求未被处理，可重试 |
| `goaway()` | 对端 GOAWAY |
| `origin_advertisement()` | 客户端收到 ORIGIN 帧（需 `receive_origin_advertisements_`），类型见 [`"ruvia/http_connection_advertisement.h"`](#api-http-connection-advertisement-h) |
| `alternative_service_advertisement()` | 收到 ALTSVC 帧 |
| `priority_update()` | 服务端收到 PRIORITY_UPDATE（[`http_priority_update`](#api-http-priority-h)） |
| `received_settings()` | 已应用的非 ACK SETTINGS（需 `receive_frame_metadata_`；ACK 不产生） |
| `received_window_update()` | 已应用的 WINDOW_UPDATE（需 `receive_frame_metadata_`）；溢出的增量或关闭/未知流上的增量不产生；零增量在任何流上都是 `PROTOCOL_ERROR` 连接错误 |
| `received_priority()` | 被接受的 HEADERS 帧的优先级字段（需 `receive_frame_metadata_`），排在该帧产生的全部事件（如请求头）之前；PRIORITY 帧不产生 |
| `push_promise()` | 客户端收到的 PUSH_PROMISE（[`http2_push_promise_event`](#api-http2-push-h)） |

帧元数据事件按线上顺序与其他事件交错排队；每个已提交的帧至多产生一个此类事件，以连接错误拒绝的帧不产生。

#### 11.4.4 `http2_server_options` 与 `http2_client_options`

按角色分拆的服务端与客户端配置聚合（编译期根除向服务端传入 `enable_push_` / `receive_origin_advertisements_` 或向客户端传入 `enable_connect_protocol_` 的死选项误配）：

| 字段 | 归属 | 默认 | 语义 |
| --- | --- | --- | --- |
| `enable_push_` | `http2_client_options` | `false` | 客户端通告接受服务端推送 |
| `receive_origin_advertisements_` | `http2_client_options` | `false` | 客户端发布 ORIGIN 事件。只应在已认证的 h2 连接直连源站时开启；RFC 8336 禁止在 h2c 或经显式代理时使用 ORIGIN |
| `enable_connect_protocol_` | `http2_server_options` | `true` | 服务端通告 `SETTINGS_ENABLE_CONNECT_PROTOCOL`（RFC 8441 §3，客户端不发送该 SETTING）；关闭时拒绝携带 `:protocol` 的 Extended CONNECT 请求 |
| `receive_frame_metadata_` | `server` / `client` | `false` | 发布 `received_settings`、`received_window_update`、`received_priority`（仅 HEADERS 优先级字段）事件，按线上顺序与其他事件交错（见 11.4.3）；关闭时不产生也不做任何元数据工作。请求伪首部顺序始终由请求头事件的 `request_view()` 提供 |
| `frame_observer_` / `field_observer_` / `context_` | `observers_` | `nullptr` | 同步帧与 HPACK 字段观察器及共用上下文（11.4.2），借用至连接销毁 |
| `max_non_progress_frames_` | `settings_` | `1000` | 非推进帧预算（见 11.4.6）；为 0 时 `server()` / `client()` 抛 `std::invalid_argument` |
| `header_table_size_`、`max_concurrent_streams_`、`initial_window_size_`、`max_frame_size_`、`max_header_list_size_` | `settings_` | `4096` / `128` / `1 MiB` / `16 KiB` / `64 KiB` | 连接前言通告的本端 HTTP/2 SETTINGS（RFC 9113 §6.5.2）。`max_concurrent_streams_` 须在 `1..65536`、`initial_window_size_ <= 0x7fffffffU`、`max_frame_size_` 须在 `16384..16777215`、`max_header_list_size_ > 0`，否则构造抛 `std::invalid_argument` |
| `request_target_policy_` | `settings_` | `strict_rfc3986` | 请求目标校验策略；非法枚举值抛 `std::invalid_argument` |
| `budget_` / `max_bytes_` | `memory_` | `nullptr` / `SIZE_MAX` | [`http_codec_memory_options`](#api-http-codec-memory-h) 限制本连接 `nghttp2` 原生工作内存。外部预算须活过连接，单连接上限须为正数 |

本端 `settings_.max_header_list_size_` 只约束接收，不限制发送。收到的 `HEADERS` / `PUSH_PROMISE` 与后续 `CONTINUATION` 的载荷字节累计不得超过这个值的四倍；超限以 `COMPRESSION_ERROR` 关闭连接。

#### 11.4.5 `class http2_connection`

稳定的 Sans-I/O HTTP/2 驱动：喂入传输字节，取出类型化事件，写出 `drain_output_batch()` 的结果。连接对象只可移动；单线程使用，不可在其回调内重入。

构造与查询：

| 成员 | 语义 |
| --- | --- |
| `server(options)` / `client(options)` | 按角色专有选项创建连接并排队本端前言/SETTINGS。`settings_.max_non_progress_frames_ == 0`、`memory_.max_bytes_ == 0` 或其他 SETTINGS 选项越界（见 11.4.4）时抛 `std::invalid_argument` |
| `local_settings()` | 返回本连接构造时生效的 `http2_settings` 快照 |
| `peer_settings()` | 收到对端首个 SETTINGS 之前为 `std::nullopt`；之后为当前生效值，每个后续 SETTINGS 刷新。服务端忽略收到的 `SETTINGS_ENABLE_CONNECT_PROTOCOL` 0 或 1（RFC 8441 §3：对服务端“没有任何影响”）。右值连接上被删除 |
| `header_block_in_progress()` | 线路上的首部块尚未收齐时为真，含首片负载未收齐或解码字段被丢弃；供传输层超时决策 |
| `received_stream_progress()` | 单调计数推进流的接收步骤：完整字段块、DATA 内容分片、END_STREAM。所有者只在其变化时续期入站无活动时钟，使非推进帧无法让空闲连接保持打开；`ruvia-web` 的续期规则见 [ruvia-web](ruvia-web.md) |
| `live_native_memory_bytes()` | 当前 `nghttp2` 原生会话占用的活跃负载字节数（不含分配器元数据） |

输入、事件与输出：

- `feed(input)`：见 `http2_feed_status`（11.4.1）。被接受的输入，其背后存储必须在该次调用产生的全部事件被取出、且借用该输入的字节视图失效之前保持存活且不变；再次 `feed()` 可能使这些视图失效。拥有型字符串右值（`std::string` 临时对象等）在编译期被删除重载拒绝，避免视图借用临时存储。
- `next_event()`：按顺序取出下一个事件，队列空时返回 `std::nullopt`。事件队列容量几何增长并保留复用。
- `drain_output_batch(max_bytes, output, observer, observer_context)`：向 `output` 追加整帧边界的输出（第一帧可超过 `max_bytes`；`max_bytes` 不受限时取出全部待写帧）；客户端前言视为一个不可分割段。将所选字节追加至 `output`；复制失败时输出游标与观察器均不变；游标总停在帧边界，并在 DATA 观察之前提交。观察器可以在回调中提交或取出更多输出，那些帧与本批无关。
- `wants_write()`：存在待写输出时为真。

客户端请求：

- `available_request_streams(local_limit)`：当前可打开的客户端请求流数，不预留。除 `local_limit` 和对端 SETTINGS 外，也受剩余客户端流号和本地流槽位约束；流虽已关闭但额度仍未归还时，仍占用槽位。服务端、不可用或正在排空的客户端连接返回 0（RFC 9113 §6.8）。
- `submit_request_head(request)`：打开请求流，由 HTTP/2 分配并返回流号。`request.kind()`（见 [`"ruvia/http_request_head_view.h"`](#api-http-request-head-view-h)）选择请求形态（RFC 9113 §8.3、§8.5，RFC 8441）：常规请求需要 `scheme_` 与 `target_`（`authority_` 可缺省）；CONNECT 只需 `authority_`；Extended CONNECT 需要 `protocol_`、`scheme_`、`authority_`、`target_`；`content_` 与 `expectation_` 只属于常规请求。字段在返回前编码并复制，调用方可随即释放输入。成功的提交租给所有者直到其终结事件或 `submit_reset()`。失败分支从不是 `accepted`：服务端为 `invalid_state`；连接不再接纳新请求为 `closed`；无空位为 `peer_stream_limit_reached` / `local_stream_capacity_reached`；对端 SETTINGS 未启用 Extended CONNECT 为 `peer_capability_unavailable`；HTTP/2 无法承载的首部为 `invalid_message`。
  - HTTP/2 和 HTTP/3 收发常规请求时，非空路径须以 `/` 开头，可跟查询；无 authority 的 URI 路径不得以 `//` 开头。仅当方案允许时，`:path` 才能为空或仅含 `?查询`；HTTP(S) 不允许空路径。`OPTIONS *` 单独处理（RFC 3986 §3.3、RFC 9113 §8.3.1、RFC 9114 §4.3.1 [勘误 7014](https://www.rfc-editor.org/errata/eid7014)）。
  - `file` 目标要求绝对路径，不能以 `//` 开头或带查询串。authority 可省略或为空，非空时只能是主机，不能带端口或用户信息（[RFC 8089 §2](https://www.rfc-editor.org/rfc/rfc8089.html#section-2)）。
  - 普通 `ws` / `wss` URI 与 HTTP(S) 一样要求非空主机，禁止用户信息。FTP 也要求非空主机，带用户信息的 `:authority` 不会被合成为 `Host`。HTTP/2 直接生成或转发普通 URI 请求时，即使方案允许省略 authority，也不得只用非空 `Host` 传达 authority；转发时须根据原请求控制数据填写 `:authority`，不能从 `Host` 猜测。`OPTIONS *` 不属于此情形（RFC 9113 §8.3.1）。没有 `:authority` 也没有 `Host` 时，若目标允许缺少 authority，写入空 `Host` 并计入字段节上限（RFC 9110 §7.2）；HTTP/3 无 authority 的目标不补此字段。
- `submit_websocket_request_head(negotiation, scheme, authority, target, headers, source)`：RFC 8441 `:protocol websocket` 的 Extended CONNECT。`Sec-WebSocket-*` 请求字段由 `negotiation` 生成，应用首部 `headers` 不得另行提供。返回值规则同 `submit_request_head()`。最终响应头用 `validate_extended_connect_websocket_client_response()`（[`"ruvia/websocket_client_handshake.h"`](#api-websocket-client-handshake-h)）校验。
- `finish_request(stream_id, trailers)`：仅客户端角色可用（服务端调用抛 `std::logic_error`），所有源字节都已被消费后调用；`trailers` 采用单次同步消费参数容器 [`argument_list<http_header_view>`](#api-borrowed-text-h)（接受 `{...}` 与临时容器），Trailer 字段在返回前编码。无 Trailer 时以空 DATA 帧承载 END_STREAM，窗口规则同 `submit_data()`，窗口不足返回 `backpressured` 且不改变状态。内容短于声明的 `Content-Length`，或 Trailer 字段非法、不允许出现在请求 Trailer（RFC 9110 §6.5.1）或超出首部列表上限时返回 `invalid_message`，不改变状态；CONNECT 隧道流或请求内容未打开的流抛 `std::logic_error`（结束隧道请用 `finish_stream()`）。
- `release_request_content(stream_id)`：在未收到 `100 (Continue)` 时放行以 `Expect: 100-continue` 暂扣的请求内容，返回 `http_request_content_release_status`（见 [`"ruvia/http_request_expectation.h"`](#api-http-request-expectation-h)）。流式客户端请求中，响应 END_STREAM 只关闭接收半边；即使已收到 `message_end`，也必须结束或显式复位请求发送半边。
- 若最终响应在客户端仍等待 `100 Continue` 时到达，未发送的请求内容作废，后续 `submit_data()` 和 `finish_request()` 返回 `closed`；可用 `submit_reset()` 结束请求半边，已排队的响应事件仍可读取。

DATA 提交（双角色）：

- `submit_data(stream_id, bytes, end_stream, max_payload_bytes)`：至多序列化 `min(bytes.size(), max_payload_bytes, 可用发送窗口)` 字节，帧头开销另计；只有返回的 `consumed_bytes_` 推进 `Content-Length` 计数。不保留输入视图或未消费后缀：调用方保存后缀，在获得输出预算和/或 WINDOW_UPDATE、SETTINGS 变化后显式重试（窗口更新不会自动产生 DATA）。`complete` 表示本输入已被消费，不表示帧已到达 socket。
  - **输出拥有化**：实际接受的正文前缀在调用返回前直接复制进最终 DATA 输出段，不经 `nghttp2` 临时 DATA 帧中转。
  - 长度与终结：先对完整输入及其终结意图校验 `Content-Length`，超出声明长度或终结时不足均返回 `{0, invalid_message}`，不提交任何前缀；流的内容未打开时抛 `std::logic_error`。
  - END_STREAM 只在本次输入全部消费后发出；结束后不能再次终结。空的终结输入仍是一个 DATA 帧：RFC 9113 §6.9.1 允许（MAY）但不要求在零窗口发送空 END_STREAM DATA，`nghttp2` 后端等待连接与流窗口都为正，这是实现限制；任一窗口不为正时返回 `{0, backpressured}` 且不改变状态，调用方待 `send_window_state()` 报告 `available_ != 0` 后重试。
  - `expectation_pending` 与 `closed` 均消费 0 字节；前者等待 `100 Continue` 或 `release_request_content()`，后者停止发送。
- `pending_data_output_bytes(stream_id)`：已序列化、仍在核心输出缓冲中的 DATA 载荷字节；与输出批次观察器一起用于已编码 DATA 与 socket 写完成记账，不能代替应用层输出预算。
- `send_window_state(stream_id)`：响应写入者判断等待发送窗口能否推进的只读状态；不存在或已关闭的流返回 `std::nullopt`。

服务端响应与推送：

- `submit_interim_response_head(stream_id, response)`：提交 1xx 临时响应（[`http_interim_response_head`](#api-http-response-h)）。
- `submit_connect_response_head(stream_id, response, generated_date = std::nullopt)`：仅用无正文、无 `Content-Length`、无 `Transfer-Encoding` 的 2xx 响应（不含 `206`）接受 CONNECT（RFC 9113 §8.5）。拒绝时使用普通最终响应头。乐观 DATA 与半关闭规则见[共享流事件](#api-http-multiplexed-stream-h)。已建立隧道上收到关联有效的 ALTSVC 时以 `PROTOCOL_ERROR` 重置该流；无效关联的 ALTSVC、非零流上的 ORIGIN 以及未知扩展帧仍忽略（RFC 7838 §4、RFC 8336 §2.1、RFC 9113 §§5.5、8.5）。
- `validate_websocket_handshake(stream_id, request, options)`：依据已解码的流状态与语义请求校验 RFC 8441 Extended CONNECT WebSocket 引导；`request` 须在调用期间存活。流不存在，或不是等待接受的 Extended CONNECT WebSocket 流时，返回 `websocket_handshake_error::invalid_request`。结果类型见 [`"ruvia/websocket_handshake_common.h"`](#api-websocket-handshake-common-h)。
- `submit_websocket_handshake(stream_id, request, validation, options, generated_date = std::nullopt)`：以校验结果提交 2xx 握手响应，成功返回 `websocket_extended_connect_negotiation`，失败返回 `http_response_head_error`。
- `submit_response_head(stream_id, response, generated_date = std::nullopt)`：只提交缓冲响应的最终头；根据流上的请求方法和当前响应生成并返回 [`http_buffered_response_write_plan`](#api-http-response-body-h)。仅在 `send_body()` 为真时，调用方还需以 DATA 发送 `content_length()` 字节。
- `submit_streaming_response_head(stream_id, response, trailer_intent, generated_date = std::nullopt)`：提交最终通用响应头，并为后续 `submit_data()` 保持合格的响应正文打开，返回 [`http_response_stream_commit_plan`](#api-http-response-stream-h)。不自动生成 `Content-Length`；显式值存在时约束提交的 DATA 总字节。
  - 上述四个响应头入口在响应无显式 `Date` 且调用方传入 `generated_date` 时生成 IMF-fixdate `date` 字段，`std::nullopt` 时不生成（协议层无时钟）。
  - 两种最终头提交都以 `invalid_message` 拒绝连接专用字段（RFC 9113 §8.2.2），唯一例外是值恰为 `chunked` 的 `Transfer-Encoding`（忽略 OWS 与 ASCII 大小写）：它是 HTTP/1 也会替换的分帧提示，HTTP/2 写入器将其省略。重复的 `Priority` 字段合成一个结构化字段字典，合法的响应参数覆盖对应的请求调度值。
- `finish_response(stream_id, trailers)`：仅服务端角色可用（客户端调用抛 `std::logic_error`），全部正文已被消费后调用；返回前编码 Trailer，此后字段存储可释放。内容未达 `Content-Length` 或 Trailer 超过当前出站字段列表上限时，返回 `invalid_message`，不关闭发送半边。无 Trailer 时按 `finish_request()` 的窗口规则可能返回 `backpressured`。
- `finish_stream(stream_id)`：任一角色不带 Trailer 地结束打开的发送半边（请求内容、响应内容、已建立隧道，或客户端仍在等待响应的 CONNECT），结果同无 Trailer 的 `finish_request()`；没有打开发送半边的流抛 `std::logic_error`。
- `submit_push_request(associated_stream_id, request)`：服务端推送（[RFC 9113 §8.4](https://www.rfc-editor.org/rfc/rfc9113.html#section-8.4)）；`request` 必须带 authority、无内容，方法为 GET、HEAD 或带 `Content-Type` 的 QUERY。`known_length(0)` 保留 `Content-Length: 0`；`streaming(0)` 尚未结束，不能推送。关联请求流须处于打开或远端半关闭状态；CONNECT 在成功应答前也可关联推送，建立隧道后则不可（§§8.4.1、8.5）。PUSH_PROMISE 只预留流，不计入对端 `SETTINGS_MAX_CONCURRENT_STREAMS`，即使对端并发上限为 0 也可预留（§5.1.2、§8.4.2）。首次响应 HEADERS（含 1xx）须有并发空位，否则返回 `http_response_head_error::peer_stream_limit_reached`，承诺仍可在有空位后应答。成功提交承诺返回用于产生响应的独立服务端请求头 [`http_stream_request_head_event`](#api-http-multiplexed-stream-h)；失败返回 [`http_submit_status`](#api-http-multiplexed-stream-h)（角色/状态不符、未收到对端 SETTINGS、连接出错或正在排空、关联流不可用或流号耗尽返回 `invalid_state`；客户端禁用推送返回 `peer_capability_unavailable`；请求非法或超出字段节上限返回 `invalid_message`；本端无法再分配流槽位返回 `peer_stream_limit_reached`）。取消未应答的承诺使用 `submit_reset()`。
- Ruvia 遵循请求 `Cache-Control: no-store`，因此这类请求不可用作推送承诺。发送返回 `invalid_message`，收到时以 `PROTOCOL_ERROR` 只复位承诺流，不影响关联请求。`no-cache` 不禁止存储，也不阻止承诺；推送响应本身是否可存储另行判断（RFC 9113 §8.4、RFC 9111 §5.2.1.5）。
- GOAWAY 排空时取消尚未以响应 HEADERS 打开的推送预约。已开始接收响应 HEADERS 的推送可在 GOAWAY 允许的流号范围内继续，即使该字段块仍在等待 CONTINUATION（RFC 9113 §§5.1、6.8、8.4.2）。

控制帧与通告：

- `submit_origin_advertisement(origins)` / `submit_alternative_service_advertisement(stream_id, origin, field_value)`：以 `nghttp2` 扩展帧发送 ORIGIN / ALTSVC（`origins` 为单次调用内同步消费的 `argument_list<std::string_view>`）；载荷上限为对端 `SETTINGS_MAX_FRAME_SIZE` 与 16384 字节中的较小者，超出上限或通告不符合[编码规则](#api-http-connection-advertisement-h)时返回 `invalid_message`。
- **流级 ALTSVC**：服务端只能在响应 `END_STREAM` 前发送，即使客户端仍在上传。客户端在接收半边已关闭的流上收到有效流级通告时，按 `STREAM_CLOSED` 重置该流（RFC 9113 §5.1）。收到对端正常 GOAWAY 后，服务端仍可在满足上述条件的普通请求流上发送流级通告，不再接纳连接级通告（RFC 7838 §4、RFC 9113 §6.8）。
- `submit_priority_update(stream_id, fields)`：仅客户端。Ruvia 等到首个服务端 SETTINGS 确认 `SETTINGS_NO_RFC7540_PRIORITIES=1` 才发送更新；未收到、缺项或值为零时返回 `peer_capability_unavailable`，不占用空闲流额度。响应已结束、流已复位或流号已跳过时返回 `closed`。可以更新空闲请求流或已预约的推送流，但不能指定空闲推送流。
  - 已指定优先级的空闲请求流与活跃请求流合计不得超过对端并发上限。重复更新同一空闲流不重复计数，但上限降低后若合计已超限，也不能更新。额度已满时，新请求可跳过较低的空闲流号，打开已指定优先级的流。超额更新不发帧并返回 `peer_stream_limit_reached`；服务端收到超额更新、目标为零或指向空闲推送流的更新，报 `PROTOCOL_ERROR` 连接错误（RFC 9218 §§2.1、7.1）。
- `submit_reset(stream_id, error)`：复位流。不归还连接发送额度，也不重新打开其他流的发送窗口；复位关联请求会取消其上仍在进行的 PUSH_PROMISE 字段块（承诺流以 CANCEL 复位，不发布事件）。`nghttp2` 已不再跟踪的流（不保留已关闭流历史，RFC 9113 §5.1）返回 `closed`。双方 END_STREAM 已关闭流后，只接受针对畸形消息的 `PROTOCOL_ERROR`，仅在本地退役该流、不发送帧。
- 服务端仅在能保证请求未交给应用处理时才可用 `REFUSED_STREAM`（RFC 9113 §8.7）。提交过响应头（含 `1xx`）、关联推送承诺或流级 ALTSVC 后，对该请求提交 `REFUSED_STREAM` 返回 `invalid_state`。
- `submit_ping()`：排队一个非 ACK PING，载荷不同于优雅排空的 PING。存活证据是收到的任何帧（含其 ACK）；ACK 不产生事件。一个探测未确认期间再次调用返回 `accepted` 但不再排队新帧。连接错误后返回 `closed`。
- `submit_max_concurrent_streams(limit)`：经协议会话排队 `SETTINGS_MAX_CONCURRENT_STREAMS`，使确认与接纳上限保持同步；可收紧或恢复固定的本地容量（128），更大值返回 `invalid_message`，连接失败返回 `closed`。
- `stream_aborted(stream_id)`：流已被放弃时为真；不存在的流视为已放弃，因此在拆除期间查询也安全。
- `stream_receive_status(stream_id)`：只读接收状态（11.4.1）。

排空与终止（排空查询词汇的跨协议定义见 [11.1.4](#api-http-multiplexed-stream-h)）：

- `begin_drain()`：优雅排空（RFC 9113 §§5.1.1、6.8）。服务端先发送 `GOAWAY(2^31-1, NO_ERROR)` 与一个 PING，在收到该 PING 的 ACK 或调用 `finish_drain()` 之前继续接纳在途请求。往返期间最多允许新开 `max_concurrent_streams_` 条请求流（以排空开始时的设置为准），跳过的流号不占额度，关闭流也不返还额度。首个超额请求收到 `RST_STREAM(REFUSED_STREAM)`，并立即触发最终 GOAWAY。客户端或已收到对端 GOAWAY 的服务端直接进入最终排空。客户端发出 GOAWAY 后到达的 PUSH_PROMISE 被丢弃。幂等，连接错误后返回 `closed`。
- `finish_drain()`：立即发送带最后对端流号的 `GOAWAY(NO_ERROR)`，不再处理更高流号；未开始排空时直接进入最终排空。可在往返等待达到所有者时限，或对端输入已结束时调用。收到合法对端 GOAWAY 时自动回送最终 GOAWAY。显式调用记录本端主动排空，最终 GOAWAY 已排队时不重复发送；连接错误后返回 `closed`。
- `terminate(error)`：立即关闭（RFC 9113 §6.8）：排队携带 `error` 与最后已处理对端流号的 GOAWAY，丢弃之后全部入站帧，`connection_error()` 报告 `error`（`no_error` 亦然）；仍打开的流不再有协议进展，后续提交返回 `closed`；也结束进行中的优雅排空。连接已出错时为空操作并保留原错误码。所有者在写完输出后关闭传输。
- `local_draining()`：本端已开始自身排空（`begin_drain()` / `finish_drain()`）。
- `peer_draining()`：收到了合法对端 GOAWAY。
- `draining()`：`local_draining() || peer_draining()`。
- `drain_final()`：最终本地 GOAWAY 已排队或收到了合法对端 GOAWAY，不会再接纳对端流，所有者可在剩余流结束后关闭。
- `drained()`：`drain_final()` 且连接不再跟踪任何流（两个方向的流都已关闭，且已交付的 DATA 凭证均已归还）；对端 GOAWAY 后剩余流结束时同样变为真。
- `connection_error()`：连接级错误码；无错误时为 `std::nullopt`。

#### 11.4.6 协议契约

流控与凭证：

- `data()` 事件（含 `message` 与 `tunnel`）携带 [`http_received_data_credit`](#api-http-multiplexed-stream-h)。`nghttp2` 的自动窗口更新被关闭：凭证归还时才把字节计入接收窗口，并按需发送连接级与流级 WINDOW_UPDATE。本端通告 1 MiB 初始流窗口，在对端确认本端 SETTINGS 之前对端只能使用 RFC 默认的 65535 字节（RFC 9113 §6.9.2）。
- 双方关闭（或流被放弃）且已交付 DATA 凭证全部归还后，流自动退役；const 查询从不改变状态。
- 致命连接错误拒绝新的流输出；已发出的 DATA 凭证仍可安全析构而不再产生帧。本端或对端的优雅 GOAWAY 仍允许已建立且仍打开的流继续输出。

字段与消息语义：

- **出站字段列表**：RFC 9113 §6.5.2 将 `SETTINGS_MAX_HEADER_LIST_SIZE` 定义为建议值；本库发送时取 `max_http_header_bytes`（64 KiB）与当前对端值的较小者。未收到设置时按 64 KiB；后续设置对下一次提交生效，包括已有流的响应和 Trailer。对端值为 0 时不能提交任何非空字段节，不影响无 Trailer 的终结。
- **出站 HPACK**：复用连接唯一的 `nghttp2` 编码器，动态表容量取 `4096` 字节与对端 `SETTINGS_HEADER_TABLE_SIZE` 的较小值；对端扩大设置不会突破本端上限。
- **压缩内存**：表容量按 RFC 7541 §4.1 的条目大小计算，不含库元数据；压缩状态不跨连接共享。
- **请求字段顺序**：HTTP/2 和 HTTP/3 本地生成的请求若带 `Host`，它排在所有伪字段之后、其余普通字段之前（RFC 9110 §7.2）。转发字段保留原顺序。
- **普通 CONNECT**：转发时可保留解析器根据 `:authority` 补出的 `Host`。HTTP/2 按规范化后的主机和端口比较，HTTP/3 要求逐字节相同。本地构造普通 CONNECT 请求时仍由目标决定 authority，不另加 `Host`。
- **索引策略**：HPACK 和 QPACK 对 `authorization`、`proxy-authorization`、`cookie`、`set-cookie` 使用 never-indexed。转发的请求字段、重发的接收响应字段和无法区分来源的尾字段也按 never-indexed 发送，以保留上一跳可能设置的 N 位语义。重新格式化转发响应的 `Content-Length` 时保留这一限制。本地请求混入单独标记为转发的字段时，逐行保留这一限制，包括提前写出的 `Host`。
- **入站同步**：字段被判定非法时以流错误复位该流，继续解码剩余字段块以保持动态表同步。每个字段块的帧载荷（含填充等附加字段）合计不得超过 `max_header_list_size_` 的 4 倍，即使解码字段被丢弃也计入；超限或 HPACK 解码失败是 `COMPRESSION_ERROR` 连接错误。
- 接收字段文本增长时先为整个名/值对预留空间再复制；请求字段容量包含合成的 `Host` 与合并的 `Cookie`。无法放入公开请求视图的首部在发布前复位其流。
- 1xx 信息头不结束接收半边，没有固定数量上限，每个字段节受解码上限约束；收到的 1xx 字段作为有序元数据保留，`Content-Length` 与 `Trailer` 不为临时或最终响应分帧；1xx 上的 END_STREAM 为畸形。
- 收到的 `Trailer` 声明在请求与响应中都是不透明元数据，不授权被禁止的实际 Trailer 字段，也不选择消息分帧。
- 通用字节合法的 `Expect` 成员按所有者既有的 417/忽略策略分类，不因成员语法被判为畸形。
- 收到的请求 `TE` 允许空列表并忽略空成员，每个非空成员必须是 `trailers`（不区分大小写）；响应 `TE` 即使为空也是畸形。
- 新生成的 OPTIONS 请求携带正文时须有 `Content-Type`，发送 TRACE 不得有正文。接收方按消息分帧消费内容，不因上述发送方约束单独拒绝请求（RFC 9110 §§9.3.7、9.3.8）。
- 活跃请求流与收到 `PRIORITY_UPDATE` 的空闲请求流合计受并发上限约束。服务端收到降低上限的 SETTINGS ACK 后，若合计已超限，即使更新的是活跃请求流，也按连接级 `PROTOCOL_ERROR` 处理。推送流的更新不占请求额度。打开低编号请求流使总数超限时，仅以 `REFUSED_STREAM` 拒绝该流，保留高编号空闲流的优先级（[RFC 9218 §7.1](https://www.rfc-editor.org/rfc/rfc9218.html#section-7.1)、[RFC 9113 §5.1.2](https://www.rfc-editor.org/rfc/rfc9113.html#section-5.1.2)）。

异常与失败：

- `nghttp2` 内部或缓存其输出时的分配失败，以及 `nghttp2` 执行回调期间抛出的异常，使连接进入致命错误（仍可排队时发送 `GOAWAY(INTERNAL_ERROR)`）并向调用方传播（分配失败为 `std::bad_alloc`）；没有事务回滚，不支持资源恢复后重试同一操作。

防滥用预算（核心没有时钟，`nghttp2` 基于时钟的复位与 glitch 限速器被关闭，改用计数）：

- 非推进帧预算 `max_non_progress_frames_`：不推进任何流的入站帧各计 1 单位：非 ACK 的 PING 与 SETTINGS、不应答本端所发 PING 的 PING ACK、WINDOW_UPDATE、PRIORITY、PRIORITY_UPDATE、GOAWAY、不带 END_STREAM 的空 DATA，以及每个扩展帧。每个完整接收的字段块、携带内容或 END_STREAM 的接收 DATA、以及每个发出的 HEADERS 或 DATA 帧返还 16 单位，并按 DATA 载荷每 KiB 再返还 1，不低于 0。未偿单位超过上限的那一帧以 `GOAWAY(ENHANCE_YOUR_CALM)` 结束连接。
- 对端诱发输出：输出未取空期间，PING ACK、SETTINGS ACK 与因对端流错误发出的 RST_STREAM 合计不超过 1000，输出完全取空后清零；连接生命周期内因对端流错误发出的 RST_STREAM 总数上限 1024，不回补。所有者主动的 `submit_reset()` 不计入。超限以 `GOAWAY(ENHANCE_YOUR_CALM)` 进入连接错误。
- Rapid Reset：每次对端复位计一次；正常完成的流只抵消一次已有复位，不能积攒未来额度。与 HTTP/3 共用 [`max_unprocessed_stream_resets`](#api-http-protocol-h)（1000），超限以 `GOAWAY(ENHANCE_YOUR_CALM)` 结束连接。
- 超过 32 项的 SETTINGS 帧，或单个字段块超过 1024 个 CONTINUATION 帧，以 `GOAWAY(ENHANCE_YOUR_CALM)` 结束连接。
- 本端 SETTINGS 未获 ACK 时不设 `SETTINGS_TIMEOUT`（RFC 9113 §6.5.3 为 MAY）；新设置在 ACK 前不生效，连接由所有者的超时约束。

由 `nghttp2` 决定的错误类别：

- 以下为 `PROTOCOL_ERROR` 连接错误（RFC 9113 §5.4.1 允许把流错误升级）：任意流上的零增量 WINDOW_UPDATE、长度不足以容纳填充或优先级字段的 HEADERS、依赖自身的 HEADERS 优先级、任一角色收到 0 与 1 以外的 `SETTINGS_ENABLE_CONNECT_PROTOCOL`、对端在本端 SETTINGS 已确认后超出 `SETTINGS_MAX_CONCURRENT_STREAMS` 的新流，以及非法的客户端前言。确认之前超出通告上限的流收到 `RST_STREAM(REFUSED_STREAM)`。
- SETTINGS 按线上顺序逐项校验。客户端拒绝服务端撤回已启用的 `SETTINGS_ENABLE_CONNECT_PROTOCOL`；收到的 `SETTINGS_NO_RFC7540_PRIORITIES` 在首帧后不得改变。即使同帧后续值恢复原值也报 `PROTOCOL_ERROR`，不确认该帧（RFC 9113 §6.5.3、RFC 8441 §3、RFC 9218 §2.1）。
- 不逐个保留已关闭流：`nghttp2` 在回调前忽略的已退役流上的帧不计入 `max_non_progress_frames_`，也不推进 `received_stream_progress()`，由所有者的无活动时钟约束。关联流已不存在时到达的 PUSH_PROMISE，其承诺流以 CANCEL 复位，承诺流号和跳过的较低空闲推送流号都视为已关闭；本端 GOAWAY 之后到达的 PUSH_PROMISE 被丢弃。PRIORITY 已弃用，合法帧不参与调度；流 ID 为 0 时仍触发连接级 `PROTOCOL_ERROR`（RFC 9113 §§5.1、5.3.2、6.3）。
- PUSH_PROMISE 必须显式携带非空 `:authority`，不能由 `Host` 代替。承诺请求没有内容，不能带 `100-continue` 期望（[RFC 9110 §10.1.1](https://www.rfc-editor.org/rfc/rfc9110.html#section-10.1.1)、[RFC 9113 §8.4.1](https://www.rfc-editor.org/rfc/rfc9113.html#section-8.4.1)）。承诺字段畸形时以 `PROTOCOL_ERROR` 复位承诺流，不影响普通关联流。若关联流已是隧道，完成 HPACK 解码后还会以 `PROTOCOL_ERROR` 复位该隧道；此时合法的承诺流以 `CANCEL` 取消，畸形的仍以 `PROTOCOL_ERROR` 复位（RFC 9113 §§8.4、8.5）。

客户端特有：

- 客户端在收到任何响应头（含 `1xx`）、关联推送承诺或有效流级 ALTSVC 之前收到 `RST_STREAM(REFUSED_STREAM)` 时发布 `request_unprocessed()` 而非 `stream_closed()`（RFC 9113 §8.7，可安全重试），连接保持可用。连接级 ALTSVC 不影响重试。收到 `PUSH_PROMISE` 帧头即表明父请求已被处理；即使在禁推送设置获确认前取消承诺，后续的 `REFUSED_STREAM` 或 `GOAWAY` 也不再把父请求标为未处理。
- 客户端在承诺的推送响应超出本端已确认的并发上限时按连接错误处理；在 PUSH_PROMISE 字段块结束前复位其关联流会一并取消该承诺。后续分片仍参与 HPACK 解码，完成时不会再次发送 `RST_STREAM(CANCEL)`（[RFC 9113 §5.4.2](https://www.rfc-editor.org/rfc/rfc9113.html#section-5.4.2)）。

`ruvia-web` 如何基于本连接调度正文队列、DATA 写入与信用记账属于 Web 层行为，见 [ruvia-web](ruvia-web.md)。

示例（服务端最小循环）：

```cpp
#include "ruvia/http2_connection.h"

auto conn = ruvia::http2_connection::server({});

// 1. 喂入从网络收到的原始字节；events_pending 时先取空事件再重新提交同一段。
auto feed_res = conn.feed(inbound_bytes);

// 2. 消费协议事件：
while (auto ev = conn.next_event()) {
    if (auto* req_head = ev->request_head()) {
        ruvia::http_stream_id stream_id = req_head->stream_id();
        ruvia::http_response resp;
        resp.status(ruvia::http_status::no_content);
        // 无正文响应由 HEADERS 一次结束；有正文时按 submit_data() 契约驱动 DATA。
        // req_head 是独立值对象，可安全脱离连接存活，无需 release()。
        (void)conn.submit_streaming_response_head(stream_id, std::move(resp));
    }
}

// 3. 取出待发往网络的编码字节（按整帧边界分批）：
std::string out;
while (conn.wants_write()) {
    out.clear();
    (void)conn.drain_output_batch(16384, out);
    // 写出 out
}
```

### 11.5 [`"ruvia/http2_observation.h"`](../ruvia-http/include/ruvia/http2_observation.h)
<a id="api-http2-observation-h"></a>

HTTP/2 帧头、HPACK 解码观察与 Akamai HTTP/2 指纹采集器 `http2_fingerprint_collector` 的独立叶子头，仅 `RUVIA_ENABLE_HTTP2`；[`"ruvia/http2_connection.h"`](#api-http2-connection-h) 公开包含本头，仅需观测类型或指纹采集器的调用方可单独包含本头而不引入完整连接状态机。

#### 11.5.1 帧头与 HPACK 观察记录

| 记录 / 字段 | 可观察事实 |
| --- | --- |
| `http2_setting_entry` | 一项 SETTINGS 参数（`id_` 与 `value_`） |
| `http2_received_priority` | 带 PRIORITY 标志的 HEADERS（及 `http2_frame_metadata::priority_` 中的独立 PRIORITY 帧）的 RFC 9113 §5.3.2 原始依赖、权重（1..256）与独占位，不代表调度策略 |
| `http2_frame_metadata` | 一个完整到达的帧，在其最后一段载荷被处理之前交付 |
| `observation_sequence_` | 从前言之后的 0 开始，按线上顺序计数 `nghttp2` 暴露的帧头（含 ACK、未知扩展、PRIORITY、CONTINUATION）；在 `nghttp2` begin-frame 回调前就被丢弃的帧（如已复位流上的 DATA）不暴露、不计数；不计传输读取与前言 |
| `payload_length_` / `stream_id_` / `type_` / `flags_` | 载荷长度、流号、帧类型与 `nghttp2` 暴露的协议 flags（未定义/保留位可能已被解析器剔除） |
| `settings_` / `settings_count_` / `settings()` / `settings_complete_` | 原始 SETTINGS 条目（含未知与重复 ID；ACK SETTINGS 无条目），`settings()` 借用内联数组（`const&& = delete`）；超过 32 项预算或长度非 6 的倍数时 `settings_complete_` 为 `false` |
| `window_increment_` / `priority_` | WINDOW_UPDATE 增量与 HEADERS/PRIORITY 优先级字段 |
| `http2_field_metadata` | HPACK 解码器事实（非重建请求字段）：`first_frame_observation_sequence_` / `frame_observation_sequence_`（HEADERS/PUSH_PROMISE 开启字段节，CONTINUATION 不另起）、`stream_id_`、`section_`（[`http_field_section`](#api-http-observation-h)：`header` / `trailer`）、`field_index_`、`phase_`（[`http_field_observation_phase`](#api-http-observation-h)：`begin` / `field` / `end`）、`name_` / `value_`（仅 `field` 阶段非空，借用解码器存储且仅在回调期间有效） |

- **同步回调约束**：`http2_frame_observer` / `http2_field_observer` 只在 `http2_connection::feed()` 内同步调用，从不在 `next_event()` 中调用；回调返回前不得修改、重入、移动或销毁连接。观察不表示协议接受，`observers_.context_` 借用至连接销毁，`nullptr` 关闭观察器且零额外分配。

#### 11.5.2 `class http2_fingerprint_collector`

收集截至客户端第一个请求字段块结束的帧与 HPACK 观察，构建标准 Akamai HTTP/2 指纹字符串 `SETTINGS|WINDOW_UPDATE|PRIORITY|PSEUDO_HEADER_ORDER`。

- 接入：`ruvia::http2_fingerprint_collector collector;` 后用 `auto conn = ruvia::http2_connection::server({.observers_ = collector.observers()});`。`observers()` 同时提供两个回调及其上下文，只能在左值上调用。采集器地址须稳定且比连接活得久。
- 状态：初始为收集中；第一个请求字段块 `end` 时变为完成（`complete()`），超出 [`http_fingerprint_options`](#api-http-observation-h) 预算、SETTINGS 不完整或位于非零流、在流 0 上观察到字段、首个请求没有伪首部，或超出内部定长缓冲容量时变为失败（`failed()`）；观察过程使用固定内联存储、零堆分配且不抛异常。完成或失败后忽略后续观察；`reset()` 清空回到收集中。
- 各段：SETTINGS 为各非 ACK SETTINGS 条目 `id:value` 以 `;` 连接；WINDOW_UPDATE 为最后一个流 0 增量，无则 `00`；PRIORITY 为独立 PRIORITY 帧及首个请求流 HEADERS 优先级的 `stream:exclusive:dependency:weight` 以 `,` 连接，无则 `0`；PSEUDO_HEADER_ORDER 为首个常规字段之前伪首部的首字母（`m`、`a`、`s`、`p`，其他取名称第二字符）以 `,` 连接。
- `fingerprint()` / `take_fingerprint() &&`：完成时返回借用内部缓冲的视图或复制为 `std::string` 并清空内部指纹，否则为空；`fingerprint()` 在右值采集器上被删除，`take_fingerprint() &&` 因构造 `std::string` 而非 `noexcept`（分配失败抛 `std::bad_alloc` 且原指纹不变）。

### 11.6 [`"ruvia/http_observation.h"`](../ruvia-http/include/ruvia/http_observation.h)
<a id="api-http-observation-h"></a>

HTTP/2 与 HTTP/3 共用的字段观察阶段、字段节类型与指纹预算。

`http_field_observation_phase` 记录 HPACK / QPACK 解码器的 `begin`（字段节开始）、`field`（解出一个字段）与 `end`（字段节解码完成）。`http_field_section` 区分被观察的字段节为普通头部（`header`）或尾部字段（`trailer`）。它们均反映解码器事实，不表示 HTTP 语义校验成功。

[`http2_fingerprint_collector`](#api-http2-observation-h) 与 [`http3_fingerprint_collector`](#api-http3-observation-h) 在首个请求字段节完成前，最多收集 `max_frames_` 帧、`min(max_bytes_, 16 MiB)` 字节。HTTP/2 计帧头和载荷，HTTP/3 计载荷；两者还计入选中字段节的名称和值字节。等于预算仍可完成，超限即失败。

## 12. HTTP/3 与 QUIC

本章除 [`"ruvia/quic_varint.h"`](#api-quic-varint-h)（无条件安装）外，其余三个头（[`"ruvia/http3_connection.h"`](#api-http3-connection-h)、[`"ruvia/http3_observation.h"`](#api-http3-observation-h)、[`"ruvia/quic_types.h"`](#api-quic-types-h)）仅在 CMake 选项 `RUVIA_ENABLE_HTTP3` 开启时安装，并以 `PUBLIC` 编译定义 `RUVIA_ENABLE_HTTP3` 传播给使用方；关闭时不编译其源码、不安装这些头，也不引入 `nghttp3` 依赖。`RUVIA_ENABLE_HTTP3` 与 `RUVIA_ENABLE_HTTP2` 相互独立。`ruvia::http` 本身仅链接 `nghttp3` 1.18.0+；QUIC v1/v2 传输连接状态机（`ngtcp2`）、QUIC-TLS 适配与自路由连接 ID / 无状态重置令牌均归属 [`ruvia-web`](ruvia-web.md) 内部实现。

HTTP/2 与 HTTP/3 共用的流标识 [`http_stream_id`](#api-http-protocol-h) 定义于 [`"ruvia/http_protocol.h"`](#api-http-protocol-h)，字段观察阶段、字段节类型与指纹采集预算定义于 [`"ruvia/http_observation.h"`](#api-http-observation-h)，响应头提交错误 [`http_response_head_error`](#api-http-response-head-error-h) 定义于 [`"ruvia/http_response_head_error.h"`](#api-http-response-head-error-h)，连接角色、提交状态、八个共享流事件（含服务端请求头 [`http_stream_request_head_event`](#api-http-multiplexed-stream-h) 与隧道结束 [`http_stream_tunnel_end_event`](#api-http-multiplexed-stream-h)）与 `http_received_data_credit` 定义于 [`"ruvia/http_multiplexed_stream.h"`](#api-http-multiplexed-stream-h)；本章说明 HTTP/3 编解码与 QUIC 基础值类型。`ruvia::web` 基于本层提供的完整 HTTP/3 + QUIC 传输服务（UDP 端点、连接 ID 分流、连接会话、生命周期、0-RTT 准入与迁移策略）见 [ruvia-web](ruvia-web.md)。

### 12.1 [`"ruvia/http3_connection.h"`](../ruvia-http/include/ruvia/http3_connection.h)
<a id="api-http3-connection-h"></a>

HTTP/3 流编解码核心：QUIC 拥有流 ID、重传、流控与包 I/O，本头拥有 QPACK 与 HTTP/3 控制流/请求流分帧（经 `nghttp3`）。仅 `RUVIA_ENABLE_HTTP3`。

#### 12.1.1 传输结果

- `http3_error_code`（底层 `std::uint64_t`）在 `RUVIA_ENABLE_HTTP3` 开启时定义于 [`"ruvia/http_multiplexed_stream.h"`](#api-http-multiplexed-stream-h)。完整枚举值和未知码处理规则见 [11.1.1](#api-http-multiplexed-stream-h)。公开契约不暴露 nghttp3 宏或库错误码。
- `http3_frame_type` 定义于 [`"ruvia/http3_observation.h"`](#api-http3-observation-h)（由本头公开包含）。

`http3_transport_status`（底层 `std::uint8_t`）是 QUIC 拥有者驱动编解码器输入输出（`read_stream()`、`read_datagram()`、`peek_output()` 及流记账调用）的结果：

| 枚举值 | 含义 |
| --- | --- |
| `accepted` | 调用已被接受并生效 |
| `would_block` | 当前没有可输出的数据 |
| `events_pending` | 输入须等待 `next_event()` 取尽上一次输入产生的事件后再提交；本次输入未被消费 |
| `closed` | 连接已失败，或该流已不存在 |
| `invalid_state` | 调用不符合角色、流状态或已绑定的控制流 |
| `protocol_error` | 本次调用使连接失败；`connection_error()` 随后给出 CONNECTION_CLOSE 应携带的码 |

`http3_transport_result` 字段：

| 字段 | 默认值 | 含义 |
| --- | --- | --- |
| `status_` | `accepted` | 上表状态 |
| `error_code_` | 空 | `protocol_error` 时、以及连接错误后的 `closed` 时设置，为 QUIC CONNECTION_CLOSE 应携带的 HTTP/3 码 |
| `credit_bytes_` | `0` | 仅 `read_stream()`：编解码器自行消费的分帧与 QPACK 字节，QUIC 拥有者应立即作为接收流控额度归还（RFC 9000 §4.1）；DATA 载荷不在其中，而经 `http_received_data_credit` 归还 |

nghttp3 在帧层识别的格式错误（伪首部缺失或非法、连接专属字段等）由 `read_stream()` 以 `protocol_error` + `H3_MESSAGE_ERROR` 报告为连接错误，这是 RFC 9114 §8 允许的将流错误升级为连接错误。

#### 12.1.2 事件类型

所有事件只由编解码器构造（构造函数私有），调用方只能通过访问器读取；拥有型内容经右值 `take_*()` 或移出事件交出。

- `http3_event`：`next_event()` 返回的只可移动事件，与 HTTP/2 的 `http2_event` 同形；恰好一个访问器返回非空指针。各访问器的 `const&&` 重载被 `= delete`，禁止从临时事件取指针（指针借用事件自身存储，事件移动或销毁后失效）。`tunnel_end()`、`transport_action()`、`deferred_consume()`、`stream_closed()`、`request_unprocessed()`、`goaway()` 只有 const 重载，因为它们不交出拥有内容。
- 八个共享流事件定义于 [`"ruvia/http_multiplexed_stream.h"`](#api-http-multiplexed-stream-h)（均携带 [`http_stream_id`](#api-http-protocol-h)）：
  - `http_stream_request_head_event`（仅服务端，经 `request_head()` 取得）：已通过验证的 HTTP/3 请求头独立值对象（RFC 9114 §4.3.1），完整成员见 [`"ruvia/http_multiplexed_stream.h"`](#api-http-multiplexed-stream-h)。`early_data()` 报告该请求头实际来自 0-RTT 早期数据（不依赖连接的 TLS 恢复协商结果）；`pseudo_header_order()` 记录 HTTP/3 线上伪首部解码顺序；`build_request(body)` 与 `expectation_plan(policy)` 与 HTTP/2 共用同一入口。
  - `http_stream_informational_head_event` / `http_stream_response_head_event`（客户端）：`head()` / `take_head()` 交出 [`http_client_response_head`](#api-http-client-response-head-h)；`request_content_signal()` 对带 `Expect: 100-continue` 的请求在首个 100 给出 `continue_`，在仍等待 100 时到达的最终头给出 `exchange_complete`；`stream_ended()` 表示最终 HEADERS 已结束流。600–999 按 5xx 处理，101 被拒绝；官方 nghttp3 在应用回调前即拒绝 000–099 的状态码。
  - `http_stream_data_event`：开启 `own_data_events_` 时拥有字节；关闭时，直接解码的 DATA 借用 `read_stream()` 的输入，QPACK 解阻后补交付的 DATA 仍由事件拥有。CONNECT 隧道字节以 `kind() == http_stream_data_kind::tunnel` 交付。`std::move(ev).take_credit()` 交出 `http_received_data_credit`，其析构归还接收额度；消费方应持有到真正读完正文。
  - `http_stream_message_end_event`：普通请求或响应的对端发送半边正常结束时发布（CONNECT 隧道接收方向结束改发 `http_stream_tunnel_end_event`）。`trailers()` 借用事件自身存储；无 Trailer 时为空。客户端收到的 Trailer 已验证并丢弃仅违反发送方 trailer 限制的字段；服务端收到解码后的普通 trailer 字段（nghttp3 拒绝 trailer 中的伪首部，RFC 9114 §4.3），可经 `take_validated_trailers() &&` 交 `http_request_trailers::adopt_validated()` 或经 `take_trailers() &&` 交 `http_request_trailers::append_received()` 吸收。
  - `http_stream_tunnel_end_event`（经 `tunnel_end()` 取得）：对端正常结束已建立隧道的发送半边。服务端接受 CONNECT 时也可能有先前收到的 FIN 等待交付，提交成功后应继续排空事件，见[共享流事件](#api-http-multiplexed-stream-h)。
  - `http3_event::stream_closed_type`（`http_stream_closed_event<http3_error_code>`）：HTTP/3 流异常退役时发布一次，正常 FIN+FIN 或已报告 `http_stream_request_unprocessed_event` 的流不发布。`source()` 记录首次中止的发起端，不因另一方向的回显而改变。两个方向均带码时，优先使用已知且非 `no_error` 的错误，同等时接收方向优先；两者均无错误语义时，先保留未知原始码，再退到 `no_error`。退役后不得再用该流 ID 提交。
  - `http_stream_request_unprocessed_event`（客户端）：只为尚未开始接收响应 HEADERS、未收到有效关联 Datagram 且未放弃接收响应的流发布。即使字段节只收到一部分、仍被 QPACK 阻塞或仅收到 `1xx`，也不再报告未处理。GOAWAY 排除的流在 `http3_goaway_event` 之后按流号升序报告；也报告以 `H3_REQUEST_REJECTED` 拒绝的流（RFC 9114 §4.1.1、§5.2）。发布未处理事件后，编解码器只为该流仍开启的方向排队本地 `H3_REQUEST_CANCELLED` 传输动作；之后不再发布该流的消息或关闭事件。
- `http3_transport_action` / `http3_transport_action_origin` / `http3_transport_action_event`：

  | 枚举值 | 含义 |
  | --- | --- |
  | `http3_transport_action::stop_sending` | STOP_SENDING：终止接收半边 |
  | `http3_transport_action::reset_stream` | RESET_STREAM：终止发送半边 |
  | `http3_transport_action_origin::local` | 编解码器要求 QUIC 拥有者发送此帧（须执行） |
  | `http3_transport_action_origin::peer` | 对端的帧，已应用于编解码器；禁止回显 |

  `stream_id()`、`action()`、`received_error()`、`error()`、`origin()` 为只读访问器。执行本地动作时发送 `received_error()` 原始值；判断错误时使用 `error()`，未知码按 `no_error` 处理。畸形消息（RFC 9114 §4.1.2）通常触发本地 STOP_SENDING 与 RESET_STREAM（`H3_MESSAGE_ERROR`）；接收方向已收齐至 FIN 时只复位发送方向，包括 QPACK 解阻后才发现的消息错误。此后没有消息事件提及该流。
- `http3_deferred_consume_event`：`read_stream()` 返回后 nghttp3 自行消费的流字节——被阻塞字段节解码后释放的分帧与 QPACK 输入，以及编解码器丢弃的 DATA（nghttp3 deferred_consume 语义）。无人持有，QUIC 拥有者应像 `credit_bytes_` 一样立即归还，不转为凭证。
- `http3_goaway_event`：对端发送 GOAWAY（[RFC 9114 §5.2](https://www.rfc-editor.org/rfc/rfc9114.html#section-5.2)）。客户端收到时 `id()` 是服务端不会处理的首个请求流 ID；服务端收到时是客户端不再接受的首个推送 ID。仅对应角色的最大标识用 `std::nullopt` 表示排空预告（服务端发送 2^62−4，客户端发送 2^62−1）；即使是预告，标识本身仍在截断范围内。若被排除的请求已开始接收响应 HEADERS 或收到有效关联 Datagram，即使流已退役，Ruvia 客户端也按 `H3_ID_ERROR` 关闭连接，不据此发布排空或重试事件。已收齐 FIN 的方向不再请求 `STOP_SENDING`（[RFC 9000 §19.5](https://www.rfc-editor.org/rfc/rfc9000.html#section-19.5)）。
- `http3_datagram_event`：本编解码器已解码请求头的请求流上的 HTTP/3 Datagram（RFC 9297 §2.1）。`bytes()` / `text()` 为 Quarter Stream ID 之后的载荷（`const&&` 删除）：**`own_data_events_ == false`（默认）时借用传入 `read_datagram(payload)` 的外部输入缓冲**，调用方必须保持 `payload` 底层存储存活且不变，直到 `next_event()` 取出的该事件视图被消费或经 `take_*()` 提取；开启 `own_data_events_ == true`（由 `ruvia-web` 的 QUIC 传输驱动开启）时拥有字节副本。`take_bytes() &&` / `take_text() &&` 分别提取为 `std::vector<std::byte>` 或 `std::string`（跨表示或从借用视图复制时非 `noexcept`，分配失败抛 `std::bad_alloc`；成功后原事件载荷置为空视图）。仅可移动构造，不可赋值。
- `origin_advertisement()`：对端 ORIGIN 帧（RFC 9412），类型 `http_origin_advertisement` 见 [`"ruvia/http_connection_advertisement.h"`](#api-http-connection-advertisement-h)。空的 Origin-Entry 与其他无法解析的 origin 一样单独忽略，后续有效条目仍可交付；条目长度超出帧内剩余字节时优先报告 `H3_FRAME_ERROR`，而非本地预算超限。

#### 12.1.3 设置、输出、观察与选项类型

`http3_wire_settings` 只包含控制流 SETTINGS（RFC 9114 §7.2.4），可按值比较。`local_settings()` 返回本端通告值，`peer_settings()` 返回已收到的对端值（供上层 QUIC 传输用于 0-RTT 会话恢复）。下表默认值表示对端省略该项时的语义，不是 `http3_settings` 的本地配置默认值。

| 字段 | 默认值 | 含义 |
| --- | --- | --- |
| `enable_connect_protocol_` | `false` | SETTINGS_ENABLE_CONNECT_PROTOCOL（RFC 9220 §3） |
| `h3_datagram_` | `false` | SETTINGS_H3_DATAGRAM（RFC 9297 §2.1.1） |
| `max_field_section_size_` | `UINT64_MAX` | SETTINGS_MAX_FIELD_SECTION_SIZE；未发送时为无限，与显式发送最大变长整数 `2^62−1` 不同 |
| `qpack_max_dtable_capacity_` | `0` | SETTINGS_QPACK_MAX_TABLE_CAPACITY |
| `qpack_blocked_streams_` | `0` | SETTINGS_QPACK_BLOCKED_STREAMS |

`http3_datagram_prefix`：一条请求流全部 HTTP/3 Datagram 前缀的 Quarter Stream ID（RFC 9297 §2.1），以 QUIC 变长整数编码在 `bytes_` 的前 `size_` 字节。`bytes()` 返回借用该对象的视图，`const&&` 重载删除以拒绝临时对象。

`http3_stream_output`：`peek_output()` 填写的一段借用输出。`stream_id_` 为所属 QUIC 流（`http_stream_id`，默认 `0`）；`buffers_[0, buffer_count_)` 为至多 16 个借用缓冲；`fin_` 表示这些字节之后流结束；`byte_size()` 返回各缓冲字节总和。

帧与字段观察类型（`http3_frame_metadata`、`http3_field_metadata`、`http3_frame_observer`、`http3_field_observer`、`http3_observers`）与 `http3_fingerprint_collector` 定义于 [`"ruvia/http3_observation.h"`](#api-http3-observation-h)（由本头公开包含），观察阶段与字段节类型与 HPACK 共用 [`http_field_observation_phase`](#api-http-observation-h) 及 [`http_field_section`](#api-http-observation-h)，详细契约见 [12.3](#api-http3-observation-h)。

- `http3_received_data_credit_sink`：接收归还的 DATA 额度——应用已消费 `stream_id` 载荷中的 `bytes` 字节，QUIC 拥有者可据此扩展流与连接接收窗口（RFC 9000 §4.1）。**回调三要素**：由连接内部的非原子引用计数额度账本持有，且在 `http3_connection` 析构时自动解绑（`received_data_credit_context_` 只需活过 `http3_connection`，比连接长寿的 `http_received_data_credit` 析构时安全丢弃归还而不再触发回调）；在连接存活期间，每当一个仍有效的 `http_received_data_credit` 析构时，在连接所属工作线程同步调用一次；`noexcept` 不得抛异常，也不得在回调内重入或销毁编解码器。

`http3_server_options` 与 `http3_client_options` 同时用于独立编解码器和上层 QUIC 传输；`enable_connect_protocol_`、`origins_` 仅服务端可配置，`receive_origin_advertisements_` 仅客户端可配置。独立编解码器另收 `http3_codec_options`，由传输驱动决定事件所有权、流控信用归还和内存预算。

| 字段 | 归属 | 默认值 | 含义 |
| --- | --- | --- | --- |
| `max_field_section_size_` | `settings_` | `64 * 1024` | 本端接受的字段节上限（通告为 SETTINGS_MAX_FIELD_SECTION_SIZE）；为 0 时构造抛 `std::invalid_argument`。出站字段节同时受本地与已知对端上限约束，按每个名称、值加 32 字节计 |
| `max_concurrent_streams_` | `settings_` | `128` | 并发请求流上限；为 0 时构造抛 `std::invalid_argument` |
| `qpack_max_dtable_capacity_` | `settings_` | `4096` | 本端 QPACK 解码器动态表容量上限；超过 `std::size_t` 范围时抛 `std::invalid_argument`。上限为零时对端仍可建立编码器流，但发送任何编码指令（包括设容量为零）都会触发 `QPACK_ENCODER_STREAM_ERROR`（[RFC 9204 §3.2.3](https://www.rfc-editor.org/rfc/rfc9204.html#section-3.2.3)、§4.2） |
| `qpack_blocked_streams_` | `settings_` | `16` | 允许被 QPACK 阻塞的流数；超过 `std::size_t` 范围时抛 `std::invalid_argument` |
| `max_stream_output_bytes_` | `settings_` | `256 * 1024` | 每条流从 `submit_data()` 到对端确认之间持有的 DATA 载荷上限；`submit_data()` 只接受放得下的前缀，停滞的对端不能使输出无界排队。为 0 时抛 `std::invalid_argument` |
| `enable_connect_protocol_` | `http3_server_options` | `true` | 服务端通告 SETTINGS_ENABLE_CONNECT_PROTOCOL（RFC 9220 §3）；关闭时带 `:protocol` 的请求是畸形请求 |
| `receive_origin_advertisements_` | `http3_client_options` | `false` | 客户端发布 ORIGIN 帧事件（仅应在已认证的 h3 源站连接上开启，RFC 9412） |
| `enable_h3_datagram_` | `settings_` | `false` | 通告 SETTINGS_H3_DATAGRAM（RFC 9297 §2.1.1）。双方均须启用；对端未启用却发送活动请求的数据报时，报告 `H3_DATAGRAM_ERROR` 连接错误。若数据报先于对端 SETTINGS 到达，收到 SETTINGS 时补验；违反 0-RTT 设置承诺时优先报告 `H3_SETTINGS_ERROR`。QUIC 拥有者还须通告非零 `max_datagram_frame_size` 传输参数 |
| `own_data_events_` | `http3_codec_options` | `false` | 把 DATA 与 Datagram 复制进事件自有存储（当底层 QUIC 解密缓冲在回调返回前即失效时开启） |
| `origins_` | `http3_server_options` | 空 | 服务端序列化 origin（RFC 9412 §2），在控制流 SETTINGS 之后立即以 ORIGIN 帧发送。借用至构造完成；内容不合法（载荷超 16384 字节等）时构造抛 `std::invalid_argument` |
| `received_data_credit_sink_` / `received_data_credit_context_` | `http3_codec_options` | `nullptr` | 归还 DATA 额度的去向及上下文；为空时归还被丢弃 |
| `frame_observer_` / `field_observer_` / `context_` | `observers_` | `nullptr` | 帧与 QPACK 字段观察器及共用上下文，借用至连接销毁 |
| `request_target_policy_` | `settings_` | `strict_rfc3986` | 请求目标校验策略；非法枚举值抛 `std::invalid_argument` |
| `memory_` | `http3_codec_options` | `{}` | [`http_codec_memory_options`](#api-http-codec-memory-h) 限制独立编解码器的 `nghttp3` 分配。`budget_` 须活过连接，`max_bytes_` 须为正数 |

本端 `max_field_section_size_`（须 `> 0`）、`qpack_max_dtable_capacity_` 与 `qpack_blocked_streams_` 作为 SETTINGS 值必须可表示为 QUIC 变长整数（不超过 $2^{62}-1$），否则构造抛 `std::invalid_argument`。

#### 12.1.4 `class http3_connection`

`http_connection_role`、`http_submit_status`、`http_finish_status`、`http_data_submit_result` 的取值与语义见 [`"ruvia/http_multiplexed_stream.h"`](#api-http-multiplexed-stream-h)；响应计划与错误类型见 [`"ruvia/http_response_body.h"`](#api-http-response-body-h)、[`"ruvia/http_response_stream.h"`](#api-http-response-stream-h)、[`"ruvia/http_response_head_error.h"`](#api-http-response-head-error-h)、[`"ruvia/http_response.h"`](#api-http-response-h)；WebSocket 类型见 [`"ruvia/websocket_handshake_common.h"`](#api-websocket-handshake-common-h) 与 [`"ruvia/websocket_client_handshake.h"`](#api-websocket-client-handshake-h)。

构造与生命周期：

| 成员 | 说明 |
| --- | --- |
| `client(options, codec)` / `server(options, codec)` | 按角色创建连接。选项非法时抛 `std::invalid_argument`（条件见 12.1.3 选项表）。 |
| 析构、移动构造/赋值 | 仅可移动（`noexcept`），不可复制。移动后源对象只能析构或被赋值。 |
| `role()` | 返回 `http_connection_role::client` 或 `server`。 |
| `bind_control_streams(control, qpack_encoder, qpack_decoder)` | 绑定本端打开的三条单向 QUIC 流（控制流、QPACK 编码器流、QPACK 解码器流），整个连接只能调用一次；重复或角色/流 ID 不符返回 `invalid_state`。 |

输入与事件：

| 成员 | 说明 |
| --- | --- |
| `read_stream(stream_id, bytes, end_stream, ts_nanoseconds)` | 交付一段 QUIC 流数据；`end_stream == http_stream_end::end_stream` 表示该流接收方向在这些字节后结束（仅左值连接可调用）。`ts_nanoseconds` 必须来自同一单调时钟且不递减。上一次输入的事件未取尽时返回 `events_pending` 且不消费。`credit_bytes_` 为应立即归还的分帧/QPACK 字节。`own_data_events_` 关闭时，输入中的 DATA 视图须保持有效，直到 `next_event()` 取尽该次调用产生的全部事件；显式构造的视图/span 不延长底层所有者寿命。 |
| `read_stream(..., bytes_type&&, ...) = delete` | 拒绝直接传入临时拥有型 `std::byte` 连续容器（例如右值 `std::vector<std::byte>`），否则借用模式下 DATA 事件会悬垂；`borrowed_span<std::byte>` 显式借用视图不受此限制。命名左值容器可正常使用。 |
| `read_stream(..., std::initializer_list<std::byte>, ...) = delete` | 拒绝 `initializer_list` 临时数组，理由同上。 |
| `next_event()` | 取出下一个事件；无事件时返回 `std::nullopt`。传输动作事件以 `origin()` 区分须执行的本地命令与已应用的对端通知。 |

- 在收全单向流类型之前收到 FIN 不报错。控制流或 QPACK 流一经识别，关闭即为 `closed_critical_stream`；若同批字节已触发协议错误，先报告该错误，结果与分开交付 FIN 一致。普通 HTTP 帧在类型、长度或载荷未收全时正常结束则为 `frame_error`（RFC 9114 §§6.2、7.1；RFC 9204 §4.2）。
- 请求流上收到仅限控制流的帧（如 `GOAWAY`）、保留的 HTTP/2 帧类型或客户端发送的 `PUSH_PROMISE`，识别帧头即报连接错误 `H3_FRAME_UNEXPECTED`，不等待之前的字段节从 QPACK 解阻。未知扩展帧仍可跳过（[RFC 9114 §7.2](https://www.rfc-editor.org/rfc/rfc9114.html#section-7.2)、[勘误 7780](https://www.rfc-editor.org/errata/eid7780)）。
- 在完整帧边界收到 FIN 时，服务端若未收到请求 `HEADERS`，以 `request_incomplete`（`H3_REQUEST_INCOMPLETE`）复位响应方向；客户端若未收到最终响应头（包括流为空或只有 `1xx`），以 `H3_MESSAGE_ERROR` 复位请求方向。两者都只报告该流的 `RESET_STREAM`，不再要求对端停止发送，其他流可继续。截断帧和非法帧顺序仍属连接错误；完整 `HEADERS` 等待 QPACK 解阻不算缺失头（[RFC 9114 §4.1](https://www.rfc-editor.org/rfc/rfc9114.html#section-4.1)、[§4.3.2](https://www.rfc-editor.org/rfc/rfc9114.html#section-4.3.2)、[§7.2.8](https://www.rfc-editor.org/rfc/rfc9114.html#section-7.2.8)）。
- 同一 SETTINGS 帧内重复已知标识符触发 `H3_SETTINGS_ERROR`，即使两次的整数编码长度不同。两端收到保留标识符 `0x00`、`0x02..0x05` 或非 `0` / `1` 的 `ENABLE_CONNECT_PROTOCOL` 也报 `H3_SETTINGS_ERROR`（[RFC 9114 §11.2.2](https://www.rfc-editor.org/rfc/rfc9114.html#section-11.2.2)、[RFC 9220 §3](https://www.rfc-editor.org/rfc/rfc9220.html#section-3)）。未知设置及 `0x1f * N + 0x21` 探测设置忽略；第二个 SETTINGS 帧触发 `H3_FRAME_UNEXPECTED`，不改变首帧已公布的限制（RFC 9114 §§7.2.4、9）。
- 客户端收到服务端发起的双向流即报 `stream_creation_error`，即使先到达的是 `RESET_STREAM` 或 `STOP_SENDING` 而非数据（RFC 9114 §6.1、RFC 9000 §3.2）。
- 对端发起的未知类型单向流在本地停止接收后，退役前到达的数据仍按原流丢弃并归还流控额度，不会作为新流类型解析；同一流的对端复位至多通知一次（[RFC 9114 §6.2](https://www.rfc-editor.org/rfc/rfc9114.html#section-6.2)、[RFC 9000 §3.5](https://www.rfc-editor.org/rfc/rfc9000.html#section-3.5)）。
- `SETTINGS` 按标识符和值成对校验。收到完整的非法设置即报 `settings_error`，无需等其余设置到达；帧长不足以容纳完整变长整数则报 `frame_error`。
- 控制流的首帧不是 `SETTINGS` 时先报 `missing_settings`。`GOAWAY`、`MAX_PUSH_ID`、`CANCEL_PUSH` 的载荷必须恰为一个完整变长整数。若 ID 首字节指示的编码宽度与载荷长度不符，立即报 `frame_error`；校验完整载荷后才执行操作。`MAX_PUSH_ID` 可重复相同值，减小则报 `id_error`（RFC 9114 §§6.2.1、7.1、7.2）。
- 推送流、`PUSH_PROMISE`、`CANCEL_PUSH` 或推送型 `PRIORITY_UPDATE` 引用未获准的推送 ID 时触发 `id_error`。允许推送的位置上，`PUSH_PROMISE` 的推送 ID 可跨多次输入；收齐变长整数才检查 ID，超出帧载荷或在整数中途收到 FIN 则报 `frame_error`（RFC 9114 §§4.6、6.2.2、7.1、7.2.5）。
- CONNECT 隧道建立后，收到 `HEADERS` 或 `PUSH_PROMISE` 即报连接错误 `H3_FRAME_UNEXPECTED`，不先检查字段预算或等待推送 ID。若此前的响应头等待 QPACK 解阻，则在确认隧道已建立后判定。单向半关闭不改变此规则（[RFC 9114 §4.4](https://www.rfc-editor.org/rfc/rfc9114.html#section-4.4)、RFC 9204 §2.2.1）。
- 请求型 `PRIORITY_UPDATE` 必须指向累计额度内的客户端双向请求流，否则报 `id_error`，即使优先级字段过长而被忽略。流方向非法为 `stream_creation_error`，帧方向或位置非法为 `frame_unexpected`；两种 `PRIORITY_UPDATE` 均只允许出现在客户端控制流上（RFC 9218 §7.2）。导致连接错误的更新之后，同批输入中的 `GOAWAY` 不再生效。

输出与流控反馈（供 QUIC 传输驱动调用）：单向流只有发起方能发送、对端能接收。向不存在的半边报告读写终止或流控反馈返回 `invalid_state`，不发布流事件。

| 成员 | 说明 |
| --- | --- |
| `peek_output(max_bytes, output)` | 借用某一条 HTTP/3 流至多 `max_bytes` 字节，不推进 nghttp3。缓冲在 `commit_output()` 之前保持有效，QUIC 须保持底层字节存活直到 `acknowledge_output()`；正文块与动态 ORIGIN 帧在确认前地址稳定。无输出返回 `would_block`。 |
| `commit_output(stream_id, bytes)` | 报告 QUIC 从最近一次成功 `peek_output()` 实际接受的前缀；纯 FIN 被接受时报告 `0`。流号或字节数不匹配返回 `invalid_state`，不推进偏移。 |
| `acknowledge_output(stream_id, bytes)` | 报告对端已确认的字节数，释放对应借用存储与 `max_stream_output_bytes_` 预算。确认超出已提交的字节返回 `invalid_state`，不推进偏移。 |
| `block_stream(id)` / `unblock_stream(id)` | QUIC 流信用耗尽时暂停该流本地发送半边的调度，获得信用后恢复；两者都不改变信用、不提交字节、不恢复应用正文源。连接错误后返回 `closed`。 |
| `shutdown_stream_read(id, peer_error)` | 报告本地接收半边终止。带对端错误码时发布 `peer` 来源的 RESET_STREAM 通知；客户端符合上述未处理判定时，`H3_REQUEST_REJECTED` 改为发布 `http_stream_request_unprocessed_event`。`std::nullopt` 应用本地终止且不发布通知。终止关键流（控制/QPACK 流）返回 `protocol_error`，码见 `connection_error()`。 |
| `shutdown_stream_write(id, peer_error)` | 报告本地发送半边终止，带码时发布 `peer` 来源的 STOP_SENDING 通知；其余规则同上。两个 `shutdown_stream_*` 都不发送 QUIC 帧，也不关闭相反半边；最终退役仍须调用 `close_stream()`。连接错误后返回 `closed`。 |
| `set_max_client_streams_bidi(max_streams)` | 仅服务端：QUIC 授予的客户端双向流累计绝对上限（不是增量或并发流数），只增不减。独立编解码器以 `max_concurrent_streams_` 为初值；QUIC 驱动使用传输层的初始额度和后续 `MAX_STREAMS`。客户端调用无效果（RFC 9000 §§4.6、19.11）。 |
| `close_stream(id, receive_error, send_error)` | QUIC 流最终退役时调用一次，分别报告接收、发送半边的应用错误码（如有）。正常 FIN+FIN 不发布关闭事件；已收齐但仍被 QPACK 阻塞的响应在解阻后交付。若此时首次报告接收重置，即使已收到 FIN 也取消未完成的字段节，之后解阻不再交付响应（[RFC 9204 §2.2.2.2](https://www.rfc-editor.org/rfc/rfc9204.html#section-2.2.2.2)）。异常退役通常发布 `http3_event::stream_closed_type`；首次报告的 `H3_REQUEST_REJECTED` 与 `shutdown_stream_read()` 使用相同的未处理判定。 |

同一请求流的两个方向独立终止。已中止的半边再次收到终止通知时不重复发布事件；退役时补报的接收错误也不会把已中止的接收半边重新判为未处理请求。请求流退役后，重复的关闭或半关闭通知不再产生事件、计入复位预算或取消待解阻的完整响应；`read_stream()` 再交付非空数据返回 `invalid_state`。

客户端提交请求前，若传输层已报告该流的发送方向终止，最终退役时补报的接收重置不为这个未提交的请求生成 QPACK 取消指令。

`shutdown_stream_read()`、`shutdown_stream_write()`、`close_stream()` 的应用错误码须在 QUIC 62 位整数范围内，允许未知码。`close_stream()` 对本地发起的单向流只能报告发送错误，对对端发起的单向流只能报告接收错误。错误码越界或向不存在的半边报告错误时返回 `invalid_state`，不退役流。

服务端编解码器按客户端双向请求流执行 [Rapid Reset 预算](#api-http-protocol-h)。对端首次 RESET_STREAM 或 STOP_SENDING 计一次，包括尚未解码请求头、仅在退役时报告接收方向复位的流。另一方向的中止及对本地取消的回显不重复计数。请求正常结束且 QUIC 通过 `commit_output()` 完整接受响应 FIN 后，才抵消一次已有复位；不以处理函数返回、提交响应头或收到 ACK 为准。超限的调用立即返回 `protocol_error`，`connection_error()` 为 `excessive_load`，QUIC 据此发送 CONNECTION_CLOSE。

`commit_output()`、`acknowledge_output()`、`unblock_stream()`、`shutdown_stream_read()`、`shutdown_stream_write()`、`close_stream()`、`begin_drain()`、`finish_drain()` 不是 `noexcept`：nghttp3 回调期间抛出的异常或分配失败（`std::bad_alloc`）先以 `internal_error` 使连接进入致命错误（见 `connection_error()`），再原样向调用方重抛。

请求提交（客户端）：

普通请求的 `:path` 与 [HTTP/2](#api-http2-connection-h) 规则一致：即使方案允许空路径，也须发送 `:path` 字段，且不能用相对路径。`ws` / `wss` 与 HTTP(S) 一样要求非空主机；WebSocket Extended CONNECT 则只使用 `http` / `https`。

提交请求头或响应头时，若声明的正文加上 HEADERS、QPACK 前缀和输出预算所需的 DATA 分帧开销下界已超过 [QUIC 单流上限](https://www.rfc-editor.org/rfc/rfc9000.html#section-19.8) `2^62−1`，则在提交前拒绝。同一响应流上先前提交的 `1xx` HEADERS 也占用偏移，收到 ACK 不会恢复额度。通过检查不保证后续任意分帧都能容纳。HEAD 响应的 `Content-Length` 描述对应 GET 的长度，不占用正文额度。

| 成员 | 说明 |
| --- | --- |
| `submit_request_head(stream_id, request)` | 在 QUIC 已分配的客户端双向流上打开请求。未使用的流号可乱序提交；同一连接上每个流号只可成功提交一次，流退役后也不能复用（RFC 9114 §4.1、RFC 9000 §2.1）。`request.kind()` 选择形态（RFC 9114 §4.3.1、§4.4，RFC 9220）：普通请求需要 `scheme_` 与 `target_`；HTTP(S)、WS(S) 和 FTP 还须提供带非空主机的 `authority_` 或 `Host`，即使是 `OPTIONS *`。这两个字段只要出现就不得为空，同时提供时须逐字节相同，不折叠主机大小写或默认端口。CONNECT 只需 `authority_`；extended CONNECT 需要 `protocol_`、`scheme_`、非空 `authority_`、`target_`；`content_` 与 `expectation_` 只属于普通请求。整个头在发布任何内容前按本地与已知对端字段节上限整体校验；伪首部与 Content-Length 等分帧字段由核心生成，凭据字段始终 never-index；公开 API 不提供原始字段节提交。流保持开启时安装拉取源，`submit_data()` 与结束调用恢复它，不保留调用方视图。返回：非客户端、非客户端双向流或重复提交为 `invalid_state`；无法以 HTTP/3 表示为 `invalid_message`；extended CONNECT 在对端 SETTINGS（或 0-RTT 记忆值）到达前为 `peer_settings_pending`，对端未启用时为 `peer_capability_unavailable`。 |
| `submit_websocket_request_head(stream_id, negotiation, scheme, authority, target, headers, source)` | RFC 9220 `:protocol websocket` 的 Extended CONNECT。与 HTTP/2 相同，`Sec-WebSocket-*` 请求字段由 `negotiation` 生成，应用首部 `headers` 不得另行提供。返回值规则同 `submit_request_head()`。最终响应头用 `validate_extended_connect_websocket_client_response()`（见 [`"ruvia/websocket_client_handshake.h"`](#api-websocket-client-handshake-h)）校验。 |
| `finish_request(stream_id, trailers)` | 仅客户端结束普通请求内容（服务端调用、CONNECT 隧道流或内容未开启均抛 `std::logic_error`；结束隧道请用 `finish_stream()`）；`trailers` 为单次同步消费参数容器 [`argument_list<http_header_view>`](#api-borrowed-text-h)（接受 `{...}` 与临时容器），非空时发送 trailer 字段节，字段必须是发送方可放入请求 trailer 的合法字段（RFC 9110 §6.5.1）且在字段节上限内。 |

客户端发起排空或收到对端 GOAWAY 后，新请求头提交返回 `closed`；已有请求仍按 GOAWAY 的截止流 ID 处理（RFC 9114 §5.2）。
若最终响应在客户端仍等待 `100 Continue` 时到达，未发送的上传作废，继续提交 DATA 或结束请求内容返回 `closed`。

正文提交（两种角色）：

| 成员 | 说明 |
| --- | --- |
| `submit_data(stream_id, bytes, end_stream = http_stream_end::keep_open)` | 只接收放得进该流输出预算的前缀。完整接收时可零复制接管右值 `std::string`、`std::vector<std::byte>` 或 `outbound_bytes`；部分接收、背压或拒绝时保留原缓冲区，重试时跳过已接收前缀。其他 `byte_view` 视图按前缀复制。空输入在 `keep_open` 下视为完成且无效果，`end_stream` 在输入全部消费后结束发送半边。若头部声明了内容长度，超出部分（或不足时终结）返回 `invalid_message` 且不消费任何字节。流内容未开启（无头、头已结束流、内容已结束）时抛 `std::logic_error`。 |
| `unacknowledged_data_bytes(stream_id)` | 已被 `submit_data()` 接受、尚未经 `acknowledge_output()` 确认的 DATA 载荷字节；无论 QUIC 是否已发送，均计入 `max_stream_output_bytes_`。 |
| `output_flushed(stream_id)` | 当前排队的 HEADERS、DATA、trailer 和 FIN 是否已全部交给 QUIC；不表示对端已确认，也不禁止继续提交正文。已移除的流返回 `true`。 |
| `available_output_bytes(stream_id)` | 剩余 DATA 容量，是该值的唯一权威；不可用或已结束的流返回 0。 |
| `finish_stream(stream_id)` | 结束任一角色的内容（包括隧道）；内容未开启时抛 `std::logic_error`。 |

响应提交（服务端，RFC 9114 §4.1–§4.3）：

| 成员 | 说明 |
| --- | --- |
| `submit_response_head(stream_id, response, generated_date = std::nullopt)` | 根据流上的请求方法和当前响应生成并返回缓冲写入计划。最终头包含 `:status`、小写字段名（§4.2）和按计划生成的 Content-Length；响应缺 `Date` 且传入 `generated_date` 时生成 IMF-fixdate `date`。拒绝连接专属字段。仅在 `send_body()` 为真时流保持开启，`submit_data()` 总量必须等于计划长度后才能 `finish_stream()`。 |
| `submit_streaming_response_head(stream_id, response, trailer_intent, generated_date = std::nullopt)` | 流式最终头：应用给出的 Content-Length 成为精确内容总量，否则内容无界。HEAD 请求、204、304 等抑制正文的响应随头结束流。请求方法使用该流收到的 `:method`，不由调用方传入。`generated_date` 语义同上。 |
| `submit_interim_response_head(stream_id, response)` | 最终头之前的 1xx 响应（§4.1）；字段节超出本地或对端上限返回 `invalid_message`。 |
| `finish_response(stream_id, trailers)` | 仅服务端结束流式响应（客户端调用、已建立的 CONNECT 隧道流或内容未开启均抛 `std::logic_error`；结束隧道请用 `finish_stream()`）：空字段节仅结束内容，否则作为尾随 HEADERS 帧发送。 |
| `submit_connect_response_head(stream_id, response, generated_date = std::nullopt)` | 以无 Content-Length、无 Transfer-Encoding、无正文的 2xx 头（不含 `206`）接受 CONNECT（§4.4）或 extended CONNECT（RFC 9220）。仍开放的方向可传输隧道 DATA。拒绝 CONNECT 使用普通最终响应头。该流未收到 CONNECT 头或已应答返回 `invalid_state`；头不能接受隧道返回 `invalid_message`。 |
| `validate_websocket_handshake(stream_id, request, options)` | 校验 RFC 9220 extended CONNECT WebSocket 引导：该流收到了 `:protocol websocket` 的 CONNECT 头，满足[共享半关闭规则](#api-http-multiplexed-stream-h)，且 `request` 带可接受的 `Sec-WebSocket-*` 字段。`request` 只需在调用期间存活。 |
| `submit_websocket_handshake(stream_id, request, validation, options, generated_date = std::nullopt)` | 接受经 `validate_websocket_handshake()` 验证的引导。提交时重新检查该流仍在等待引导响应且符合握手条件；验证不会保留提交资格。200 头携带协商的子协议与 permessage-deflate 参数，流随后成为隧道。成功返回 `websocket_extended_connect_negotiation`。 |

**互操作限制**：

- nghttp3 1.19.0 会拒收 HTTP/3 客户端收到的 `204` CONNECT 响应之后的隧道 DATA；RFC 9114 §4.4 规定所有 2xx 都开启隧道。与该版本互通时，接受 CONNECT 请用 `200`。
- nghttp3 1.20.0 接收 `:authority` 时不接受 `@`，因此即使 FTP 允许用户信息，含用户信息的请求也无法由该版本接收。

数据报、设置与扩展帧：

| 成员 | 说明 |
| --- | --- |
| `read_datagram(payload)` | 一个 QUIC DATAGRAM 帧（RFC 9221）载荷，内含 HTTP/3 Datagram（仅左值连接可调用，并编译期拒绝临时拥有型 `std::byte` 连续容器与 `std::initializer_list<std::byte>`）。服务端收到超出客户端双向流累计额度的请求 ID 时报告 `H3_ID_ERROR` 连接错误；额度内的未知请求或接收半边已关闭时静默丢弃。支持数据报的 CONNECT 被最终响应拒绝后，两端均丢弃在途数据报，错误响应的正文和 FIN 仍正常交付。即使 QPACK 仍阻塞，收齐流字节和 FIN 后到达的数据报也不会中断待解码的消息。接收半边仍开着但已知请求不支持数据报时以 `H3_DATAGRAM_ERROR` 仅中止该请求。Quarter Stream ID 截断、超过 `2^60−1`，或 `enable_h3_datagram_` 关闭时收到数据报，均为 `H3_DATAGRAM_ERROR` 连接错误。成功交付时发布 `http3_datagram_event`，负载可为空（RFC 9297 §§2、2.1、3.2）。 |
| `datagram_prefix(stream_id)` | 该流 HTTP/3 Datagram 的 Quarter Stream ID 前缀。须已向 QUIC 完整提交本端启用数据报的 SETTINGS，且对端也已启用（含可用的 0-RTT 记忆设置），无需等待后续控制帧或 ACK（RFC 9297 §2.1.1）。请求须支持数据报且发送半边开启；接收半边正常结束不影响发送。普通请求、普通 CONNECT 和 WebSocket 不可发送。 |
| `local_settings()` | 构造后即可读取生效的线上设置，不含并发上限、发送缓存、目标解析策略或回调。 |
| `peer_settings()` | 对端 SETTINGS 到达前为 `std::nullopt`。 |
| `header_block_in_progress()` | 是否有接收字段节已开始 QPACK 解码（`begin`）而尚未完成或被放弃；实现为活动接收字段节计数非零。 |
| `received_stream_progress()` | 单调递增的入站应用流进展计数（完成接收一个合法字段节或交付非空流载荷时递增），供驱动判定连接是否有真实应用进展。 |
| `submit_origin_advertisement(origins)` | 仅服务端：在已绑定的控制流上排队一个 [ORIGIN 帧](https://www.rfc-editor.org/rfc/rfc9412.html#section-2.1)（`origins` 为单次调用内同步消费的 `argument_list<std::string_view>`）。含帧头在内的单帧超过总预算时返回 `invalid_message`；仅因未确认数据占用额度时返回 `backpressured`，待 ACK 释放额度后可重试。 |
| `submit_priority_update(stream_id, fields)` | 仅客户端：为开启中的客户端双向请求流在控制流上排队 RFC 9218 PRIORITY_UPDATE 帧；`http_priority_fields` 见 [`"ruvia/http_priority.h"`](#api-http-priority-h)。已退役的流返回 `closed`；响应方向已收到 FIN 或停止接收时，即使上传尚未结束也返回 `closed`。服务端的响应优先级通过响应 `Priority` 字段表达。 |
| `stream_priority(stream_id)` | 仅服务端：开启中请求流当前的 RFC 9218 优先级（综合请求 `Priority` 字段与 PRIORITY_UPDATE）。 |

排空与连接错误（RFC 9114 §5.2，跨协议词汇见 [11.1.4](#api-http-multiplexed-stream-h)）：

| 成员 | 说明 |
| --- | --- |
| `begin_drain()` | 服务端发送仍接纳在途请求的 shutdown-notice GOAWAY；客户端或已收到对端 GOAWAY 的服务端直接进入最终排空。未绑定控制流时返回 `invalid_state`，连接错误后返回 `closed`。 |
| `finish_drain()` | 服务端通常在至少一个往返后调用，最终 GOAWAY 指明不再处理的首个请求流。服务端收到对端 GOAWAY 时自动回送最终 GOAWAY；若控制流尚未绑定，则在绑定成功时回送。重复调用不重复发送。未绑定控制流时返回 `invalid_state`，连接错误后返回 `closed`。 |
| `local_draining()` | 本端已开始自身排空（`begin_drain()` / `finish_drain()`）后为 `true`。 |
| `peer_draining()` | 收到合法对端 GOAWAY 后为 `true`。 |
| `draining()` | `local_draining() \|\| peer_draining()`。 |
| `drain_final()` | 本端进入最终排空阶段或收到合法对端 GOAWAY 后为 `true`。 |
| `drained()` | 无连接错误、`drain_final()` 且无跟踪中的请求流；本端待发的最终 GOAWAY 须已交给 QUIC，服务端还须交付待发的 ORIGIN。仅收到对端 GOAWAY 的客户端不必主动发送 GOAWAY。已收到部分请求帧的流仍须排空，只有 `PRIORITY_UPDATE` 而未收到请求的流不阻塞排空（RFC 9218 §7）。不等待 ACK。 |
| `connection_error()` | 连接失败时的 HTTP/3 错误码，供 CONNECTION_CLOSE 使用；未失败为 `std::nullopt`。 |
| `live_native_memory_bytes()` | 当前 `nghttp3` 原生状态占用的活跃负载字节数；与外部传输层共用同一 [`http_codec_memory_options`](#api-http-codec-memory-h) 账本时反映共享账本的合计活跃负载字节数。 |

GOAWAY 的截止流号本身也在拒绝范围内。若服务端已将最后一个可用请求流（`2^62−4`）交给应用，便没有更大的合法截止流号，主动排空和回应对端排空时都省略 GOAWAY。反之，发送 GOAWAY 时该流若只收到部分首部，则不再交付应用，按 `H3_REQUEST_REJECTED` 拒绝（[RFC 9114 §5.2](https://www.rfc-editor.org/rfc/rfc9114.html#section-5.2)、[§4.1.1](https://www.rfc-editor.org/rfc/rfc9114.html#section-4.1.1)）。

入站字段节按 QPACK 解码顺序通知 `field_observer_` 并计量。每个字段（含伪首部和被 HTTP 层过滤的字段）按名称字节数、值字节数再加 32 字节计入 `max_field_section_size_`。每个 1xx、最终头和 Trailer 独立计量；即使某字段已使消息无效，同节继续解码出的字段仍计入限额。超限时 `read_stream()` 返回 `protocol_error`，以 `H3_EXCESSIVE_LOAD` 终止连接。

等待 QPACK 动态表更新时，若新增受阻流会超过 `SETTINGS_QPACK_BLOCKED_STREAMS`，`read_stream()` 以 `QPACK_DECOMPRESSION_FAILED` 终止连接（[RFC 9204 §2.1.2](https://www.rfc-editor.org/rfc/rfc9204.html#section-2.1.2)）。受阻流数量未超限时，未解码的字段节另受缓冲预算约束，超出即报告 `H3_EXCESSIVE_LOAD`，不再等待编码器流。整块和分片输入的错误优先级相同。

QPACK 动态表插入计数达到字段节要求后，受阻流才继续解码；单独更新容量不增加插入计数。即使是空的 Trailer 字段节也必须带两个前缀整数。`HEADERS` 声明的载荷不足 2 字节时立即报 `QPACK_DECOMPRESSION_FAILED`，不等待前一字段节解阻（[RFC 9204 §4.5.1](https://www.rfc-editor.org/rfc/rfc9204.html#section-4.5.1)）。服务端在最终 `GOAWAY` 后拒绝新请求时，按 QPACK 规则发送 `Stream Cancellation`，释放该流的动态表引用（RFC 9204 §§2.2.1、2.2.2.2、4.4.2）。

QPACK 字符串字面量超出解码上限时，错误码按字面量所在位置区分：请求流字段节为 `QPACK_DECOMPRESSION_FAILED`，即使解阻时才发现也不变；编码器流指令为 `QPACK_ENCODER_STREAM_ERROR`（[RFC 9204 §7.4](https://www.rfc-editor.org/rfc/rfc9204.html#section-7.4)）。

本地 Trailer 字段数和字节预算也在过滤前计量，包括未交付给应用的 `Host`、`Content-Length` 等字段。超出该预算时按流级消息错误处理，不把过滤后的子集作为正常消息结束交付。

请求头、响应头和 Trailer 逐字段校验语法、禁止字段、字段数和消息语义。CONNECT 请求无消息内容：非 Capsule 隧道允许省略 `Content-Length` 或声明一次十进制零；Capsule 隧道须省略它。字段节中的流级语义错误以 `H3_MESSAGE_ERROR` 中止该流，不发布非法头（RFC 9114 §4.1.2）。接收方向已收齐至 FIN（包括本次输入携带 FIN）时不再请求 `STOP_SENDING`，发送方向仍可请求 `RESET_STREAM`。字段节结束时再核对必备伪首部、`enable_connect_protocol_` 与 `:protocol`、`:authority` 与 `Host` 的原始值、声明长度及合成 `Host` 和合并 `Cookie` 后的字段总数。通过后发布 [`http_stream_request_head_event`](#api-http-multiplexed-stream-h) 或响应头事件；有正文的消息还须满足声明长度与实际正文及终结一致。

### 12.2 [`"ruvia/quic_varint.h"`](../ruvia-http/include/ruvia/quic_varint.h)
<a id="api-quic-varint-h"></a>

RFC 9000 §16 62 位变长整数编解码，供 QUIC 包分帧、HTTP/3 流分帧（RFC 9114 §7）与 Capsule / HTTP Datagram（RFC 9297）共用。

| 声明 | 契约 |
| --- | --- |
| `quic_varint_max` | 最大可编码值 $2^{62}-1$ |
| `quic_varint` | 解码出的数值 `value_` 与所占线上字节数 `encoded_bytes_`（1、2、4 或 8，支持 `==`） |
| `quic_varint_error` | 编码错误枚举：`value_out_of_range`（`value > quic_varint_max`）、`output_too_small`（`output` 长度不足） |
| `quic_varint_size(value)` | 前置条件 `value <= quic_varint_max`：返回编码所需线上字节数（`< 2^6` 为 1、`< 2^14` 为 2、`< 2^30` 为 4、其余返回 8；不抛错也不报错，越界拦截由 `encode_quic_varint` 负责） |
| `decode_quic_varint(input)` | 输入为空或不足首字节高 2 位宣告的长度时返回 `std::nullopt` |
| `encode_quic_varint(output, value)` | 将 `value` 编码写入 `output` 开头并返回写入字节数；`value > quic_varint_max` 或 `output` 过小时返回对应 `quic_varint_error` 且不写入 |

### 12.3 [`"ruvia/http3_observation.h"`](../ruvia-http/include/ruvia/http3_observation.h)
<a id="api-http3-observation-h"></a>

HTTP/3 帧类型、QPACK 字段解码观察与 HTTP/3 指纹采集器 `http3_fingerprint_collector` 的独立叶子头，仅 `RUVIA_ENABLE_HTTP3`；[`"ruvia/http3_connection.h"`](#api-http3-connection-h) 公开包含本头，仅需观测类型或指纹采集器的调用方可单独包含本头而不引入完整 HTTP/3 连接状态机。

#### 12.3.1 帧类型与 QPACK 观察记录

- **`http3_frame_type`**：覆盖 RFC 9114 §7.2、RFC 9412 §2、RFC 9218 §7.2 的帧类型；列表外的未知与保留类型（§7.2.8）保留其原始数值。
- **`http3_frame_metadata`**：编解码器在请求流或对端控制流上读完的帧头（RFC 9114 §7.1），在载荷处理前交付；`observation_sequence_` 为连接内从 0 起按 `read_stream()` 接收顺序计数的帧头序号，`stream_id_` 为 `http_stream_id`（默认 `0`）。
- **`http3_field_metadata`**：一个接收字段节的 QPACK 解码事实（RFC 9204），非已验证字段；`stream_id_` 为 `http_stream_id`（默认 `0`），`section_` 为 [`http_field_section`](#api-http-observation-h)（`header` / `trailer`），`phase_` 为 [`http_field_observation_phase`](#api-http-observation-h)（`begin` / `field` / `end`），`name_` / `value_` 仅在 `field` 阶段非空并借用解码器存储（被阻塞的字段节在动态表引用解出后才观察）。
- **同步回调约束**：`http3_frame_observer` / `http3_field_observer` 仅在 `http3_connection::read_stream()` 内同步调用，从不在 `next_event()` 中调用；回调返回前不得修改、重入、移动或销毁连接。观察不意味着接受，QPACK 编解码流与其他单向流类型不分帧且不被观察，`nullptr` 关闭观察器且无额外分配。

#### 12.3.2 `class http3_fingerprint_collector`

收集直到客户端首个请求头块结束为止的 HTTP/3 帧与 QPACK 字段观察，生成确定性指纹字符串 `CONTROL_FRAMES|FIRST_STREAM_ID|PSEUDO_HEADER_ORDER`。

| 成员 | 说明 |
| --- | --- |
| 构造函数 | `http_fingerprint_options`（见 [`"ruvia/http_observation.h"`](#api-http-observation-h)，默认 `max_frames_ = 32`、`max_bytes_ = 16384`）限定首个请求头块完成前可观察的帧数与帧/字段字节数，超出即失败。 |
| `observe_frame(frame)` | 记录客户端控制流（流 ID 模 4 余 2）上的帧，格式为 `类型十进制:载荷长度`，多帧以 `;` 分隔。 |
| `observe_field(field)` | 只处理 `header` 字段节：首个客户端双向流（流 ID 模 4 余 0）的伪首部顺序，`:method`→`m`、`:authority`→`a`、`:scheme`→`s`、`:path`→`p`、`:protocol`→`pr`，其余伪首部取名称首字母，以 `,` 分隔；伪首部出现在普通字段之后、首个字段节位于非客户端双向流、或节结束时无伪首部均失败。该节 `end` 时生成指纹并进入完成态。 |
| `reset()` | 清空全部状态，回到收集态（保留预算）。 |
| `observers()` | 一次取得帧与字段回调及其上下文，赋给 `observers_`。仅左值可调用；采集器地址须稳定且比连接活得久。 |
| `complete()` / `failed()` | 是否已生成指纹 / 是否因预算、格式或内部定长缓冲容量耗尽而失败（失败后不再收集，直到 `reset()`）。观察过程使用固定内联存储、零堆分配且从不抛出。 |
| `fingerprint()` / `take_fingerprint() &&` | 完成时返回借用内部缓冲的视图或复制为 `std::string` 并清空内部指纹，否则为空；`fingerprint()` 在右值采集器上被删除，`take_fingerprint() &&` 因构造 `std::string` 而非 `noexcept`（分配失败抛 `std::bad_alloc` 且原指纹不变）。 |

```cpp
ruvia::http3_fingerprint_collector collector;
auto connection = ruvia::http3_connection::server({.observers_ = collector.observers()});
// ... read_stream() 之后：
if (collector.complete()) {
    std::string_view fp = collector.fingerprint();  // 形如 "控制流帧|首个请求流 ID|伪首部顺序"
}
```

### 12.4 [`"ruvia/quic_types.h"`](../ruvia-http/include/ruvia/quic_types.h)
<a id="api-quic-types-h"></a>

QUIC v1/v2 版本常量、Connection ID 与无状态重置令牌的轻量值类型叶子头，仅 `RUVIA_ENABLE_HTTP3`；供 `ruvia-web` 的 QUIC 传输层与仅需 QUIC 标识/版本常量的调用方直接使用。

| 声明 | 契约 |
| --- | --- |
| `quic_version_v1 = 0x00000001U`、`quic_version_v2 = 0x6b3343cfU` | QUIC v1（RFC 9000）与 QUIC v2（RFC 9369）版本号 |
| `quic_max_cid_bytes = 20`、`quic_min_initial_dcid_bytes = 8`、`quic_stateless_reset_token_bytes = 16`、`quic_min_stateless_reset_random_bytes = 5` | RFC 9000 连接 ID 与无状态重置尺寸常量 |
| `quic_timestamp`、`http3_quic_stateless_reset_token` | 单调纳秒时间戳（`std::uint64_t`）与 16 字节无状态重置令牌 |
| `class quic_cid final` | 0..20 字节值语义 Connection ID（RFC 9000 §17.2）：默认构造为空 CID（`size() == 0`）；`explicit quic_cid(byte_view)` 超出 `max_bytes`（20）抛 `std::invalid_argument`；`try_from_value(byte_view)` 超长返回 `std::nullopt`；`bytes() const&` 与 `data() const&` 借用内联数组（`RUVIA_LIFETIMEBOUND`，均 `const&& = delete`）；支持 `==` |

## 13. WebSocket、Capsule 与 CONNECT-UDP

本章覆盖 RFC 6455 / RFC 7692 WebSocket 的握手与 Sans-I/O 帧状态机，以及 RFC 9297 Capsule Protocol / HTTP Datagram 与 RFC 9298 CONNECT-UDP 的纯协议值类型。它们不持有 socket、不调度 I/O；Web 层的 `ruvia::websocket`、隧道与路由配置见 [ruvia-web](ruvia-web.md)。HTTP/2（RFC 8441）与 HTTP/3（RFC 9220）Extended CONNECT 的握手成员函数属于各自连接类型，见 [`"ruvia/http2_connection.h"`](#api-http2-connection-h) 与 [`"ruvia/http3_connection.h"`](#api-http3-connection-h)。

### 13.1 [`"ruvia/websocket_handshake.h"`](../ruvia-http/include/ruvia/websocket_handshake.h)
<a id="api-websocket-handshake-h"></a>

服务端 HTTP/1.1 WebSocket 打开握手：校验 HTTP/1.1 Upgrade 请求、派生 Accept 键、解析 `permessage-deflate` 参数、维护子协议集合并生成拥有型 101 响应计划。HTTP/1.1 与 Extended CONNECT 共用的服务端握手选项、错误枚举与 Extended CONNECT 协商结果定义于本头公开包含的 [`"ruvia/websocket_handshake_common.h"`](#api-websocket-handshake-common-h)。

#### 13.1.1 常量、Accept 派生、`permessage-deflate` 参数与 `class websocket_subprotocol_set`

- `websocket_accept_key` / `encode_websocket_accept(output, key)` / `compute_websocket_accept(key)`：按 RFC 6455 §4.2.2 计算 `base64(SHA-1(key + GUID))`（固定 28 个 ASCII 字符），分别原地写入 `std::span<char, 28>` 或返回 `std::string`。
- `Sec-WebSocket-Extensions` 的带引号参数值解码后必须是非空 token。生成扩展 CONNECT 提议时可写 `server_max_window_bits="8"`，但不能写 `server_max_window_bits="\8"`；接收时两者都表示 8（RFC 6455 §9.1、RFC 9110 §5.6.4）。
- `permessage_deflate_params` / `parse_permessage_deflate_params(element)`：解析单条 `Sec-WebSocket-Extensions` 扩展元素（提议与响应共用语法，RFC 7692 §7.1）：名称须为 `permessage-deflate`，每个参数已定义、至多出现一次且窗口位在 `8..15`；因 `client_max_window_bits` 在客户端提议中可无值而在响应中须带值，以 `client_max_window_bits_present_` 与 `client_max_window_bits_` 区分“出现无值”与“携带数值”（角色策略由外部握手校验执行）。其他扩展名或语法畸形返回 `std::nullopt`。

`websocket_subprotocol_set` 是无分配、已校验的 RFC 6455 子协议集合，内联保存最多 `max_websocket_subprotocols`（64）个不同协议的 `std::string_view`。集合只借用：每个元素借用传入 `borrowed_text` 指向的存储（`borrowed_text` 拒绝右值拥有型字符串，见 [`"ruvia/borrowed_text.h"`](#api-borrowed-text-h)），集合存活期间该存储必须保持有效且不变。默认构造为空集合，可复制。

| 成员 | 语义 |
| --- | --- |
| `append(protocol)` | 严格追加一个协议：必须是合法 HTTP token（`is_valid_http_header_name`）、集合未满且尚未出现；任一不满足返回 `false` 且集合不变。用于配置与客户端发出的提议（RFC 6455 §4.1 要求唯一） |
| `append_list(value)` | `append()` 的逗号列表形式：逐元素严格追加，空列表元素被忽略；任一元素非法、重复或超出容量返回 `false`。失败前已追加的元素保留 |
| `append_offered_list(value)` | 接收到的 `Sec-WebSocket-Protocol` 提议：唯一性只约束发送方（RFC 6455 §4.1），§4.2.1 不要求接收方检查，因此重复协议被跳过而非报错；非法 token 或超过 64 个不同协议返回 `false`（超量提议按非法握手拒绝，不截断） |
| `contains(protocol)` | 精确（大小写敏感）比较是否含该协议 |

#### 13.1.2 HTTP/1.1 校验与 `class http1_websocket_handshake_plan`

`validate_http1_websocket_handshake(request, body_plan, options)` 校验 RFC 6455 HTTP/1.1 打开握手，不创建也不写响应：

- 方法必须为 `GET`、版本为 HTTP/1.1，`Host` 必须非空；`body_plan`（解析器给出的 [`http1_request_body_plan`](#api-http1-server-request-h)）的分帧不得需要消费正文。RFC 6455 不禁止 Upgrade 请求带 `Content-Length`，`Content-Length: 0` 被接受，正长度或 chunked 仍有字节须先消费，返回 `invalid_request`。
- `Connection` 须含 `upgrade` 选项，`Upgrade` 须含无版本的 `websocket`（大小写不敏感）；`Sec-WebSocket-Key` 恰好一个且为 24 字符规范 base64（解码为 16 字节）；`Sec-WebSocket-Protocol`、`Sec-WebSocket-Extensions` 语法合法；然后检查版本 `13` 与 `options.require_subprotocol_`。
- HTTP/1.1 与 Extended CONNECT 都要求 `Sec-WebSocket-Version` 是单个无前导零的十进制数 `0..255`。语法错误返回 `invalid_request`；只有合法但不支持的版本才返回 `unsupported_version` 并通告版本 `13`（RFC 6455 §§4.3、4.4）。
- HTTP/1.1 和 Extended CONNECT 握手均允许省略 `Origin`。客户端本地生成时只允许 `null` 或单个 ASCII 来源（RFC 6455 §4.1）；转发和服务端接收时还允许合法的空格分隔来源列表（RFC 6454 §7.1）。这是语法校验，不代替应用的来源授权。
- 返回 `tl::expected<void, websocket_handshake_error>`（见 [`websocket_handshake_error`](#api-websocket-handshake-common-h)）；`noexcept`。

`prepare_http1_websocket_handshake(request, options)` 必须在校验成功后调用：计算 `Sec-WebSocket-Accept`，按 `options` 选择子协议并协商压缩，复制选中子协议与附加响应字段，返回不借用请求或服务端偏好存储的 `http1_websocket_handshake_plan`。异常：附加字段非法或属握手专有字段抛 `std::invalid_argument`；响应头超出字段节上限抛 `std::length_error`；`deflate_.deflater_` 越界抛 `std::invalid_argument`；分配失败传播。

`http1_websocket_handshake_plan` 是拥有型 HTTP/1.1 `101 Switching Protocols` 响应计划，只能移动构造（复制与任何赋值均删除）：

| 成员 | 语义 |
| --- | --- |
| `subprotocol()` | 选中的子协议（未选中为空），借用计划；右值重载删除 |
| `take_subprotocol() &&` | 移出内部选中的子协议 `std::string` 并将其置空（`noexcept`）。**顺序约束**：`for_each_response_part()` 直接读取内部 `subprotocol_` 生成 `Sec-WebSocket-Protocol` 响应行，调用方**必须先执行完 `for_each_response_part(visitor)` 并写出 101 响应头，再调用 `std::move(plan).take_subprotocol()`**；若先移出子协议，后续响应输出将遗漏 `Sec-WebSocket-Protocol` 首部 |
| `compression()` | 编码进本响应的确切 `permessage-deflate` 协商，用于配置随后的 `websocket_protocol`，不要另行重算 |
| `for_each_response_part(visitor)` | 依次以 `std::string_view` 调用 `visitor`，产出完整响应头：固定前缀 `HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: `、accept 值、CRLF；有子协议时 `Sec-WebSocket-Protocol: ` 行；启用压缩时 `Sec-WebSocket-Extensions: ` 行（`permessage-deflate` 及 `server_no_context_takeover`、`client_no_context_takeover`、`server_max_window_bits=N`、`client_max_window_bits=N` 参数）；各附加字段 `name: value` 行；终止空行。各视图借用计划自身或静态存储，适合 scatter-gather 写入；计划须存活且不被移动，直到写入完成。右值重载删除 |

HTTP/2 与 HTTP/3 的服务端握手共用 [`"ruvia/websocket_handshake_common.h"`](#api-websocket-handshake-common-h) 中的 `websocket_server_handshake_options` 与 `websocket_handshake_error`。提交时按各版本的字段节预算计入 `:status`、协商字段和附加字段；超出预算返回 `http_response_head_error::invalid_message`，不提交握手。非法或握手专有的附加字段抛 `std::invalid_argument`。签名与状态规则见 [`"ruvia/http2_connection.h"`](#api-http2-connection-h) 与 [`"ruvia/http3_connection.h"`](#api-http3-connection-h)。

```cpp
// 解析器已给出 request 与 body_plan
const std::array<std::string_view, 2> protocols{"chat.v1", "json.v1"};
const auto checked = ruvia::validate_http1_websocket_handshake(request, body_plan, {.supported_subprotocols_ = protocols, .require_subprotocol_ = true});
if (!checked) {
    // 以 make_http_protocol_error(checked.error()) 生成 400，再 apply_websocket_handshake_error_headers(checked.error(), response)
} else {
    auto plan = ruvia::prepare_http1_websocket_handshake(request, {.supported_subprotocols_ = protocols});
    plan.for_each_response_part([&](std::string_view part) { /* 收集 iovec */ });
    ruvia::websocket_protocol ws({.compression_ = plan.compression()});
}
```

### 13.2 [`"ruvia/websocket_client_handshake.h"`](../ruvia-http/include/ruvia/websocket_client_handshake.h)
<a id="api-websocket-client-handshake-h"></a>

客户端 WebSocket 打开握手：与 HTTP 版本无关的子协议 / `permessage-deflate` 提议拥有者、HTTP/1.1 Upgrade 请求生成与 101 响应校验、Extended CONNECT（RFC 8441 / RFC 9220）2xx 响应校验，以及统一的客户端握手错误枚举。

#### 13.2.1 类型与错误

`websocket_client_negotiation_config_view` 是借用型配置：`subprotocols_` 为按偏好排列的提议子协议（默认空），`deflate_` 为 [`websocket_client_deflate_offer`](#api-websocket-protocol-h)（默认不提议压缩）。两者在 `websocket_client_negotiation` 构造时复制一次。

`websocket_client_handshake_error` 是 HTTP/1.1 Upgrade（RFC 6455 §4.1）与 Extended CONNECT 共用的唯一失败形状：

| 值 | 含义 |
| --- | --- |
| `response_status` | HTTP/1.1 下状态不是 `101`；Extended CONNECT 下不是 2xx |
| `stream_closed` | Extended CONNECT：2xx HEADERS 已结束该流 |
| `accept` | HTTP/1.1：`Sec-WebSocket-Accept` 缺失、重复或与密钥不符 |
| `upgrade` | HTTP/1.1：缺少 `Upgrade: websocket` |
| `connection` | HTTP/1.1：缺少 `Connection: Upgrade` |
| `subprotocol` | 响应带多个 `Sec-WebSocket-Protocol`，或所选值为空、不在本端提议列表中 |
| `extensions` | 响应含 `Sec-WebSocket-Extensions` 时，按线序合并各行并忽略空成员；若结果为空、含多个扩展或不是符合本端提议的 `permessage-deflate`，则校验失败（[RFC 6455 §11.3.2 勘误 3433](https://www.rfc-editor.org/errata/eid3433)、RFC 9110 §5.6.1.2） |
| `forbidden_field` | Extended CONNECT：响应带连接专用字段（RFC 9113 §8.2.2、RFC 9114 §4.2） |

`websocket_client_negotiation_result_view` 是成功结果：`selected_subprotocol_` 为服务端选中的子协议（未选中为空视图），借用传入的响应字段 / 响应头；`compression_` 为服务端确认的 [`websocket_compression`](#api-websocket-protocol-h)，用于配置客户端 `websocket_protocol`。

#### 13.2.2 `class websocket_client_negotiation`

与 HTTP 版本无关的 RFC 6455 / RFC 7692 客户端协商拥有者，只能移动构造。配置在构造时复制一次；它为 HTTP/1.1 Upgrade 或 Extended CONNECT 提供请求字段，并校验服务端的确切选择。移动后请从新对象重新获取提议视图；源对象只发送版本字段，不再接受子协议或压缩扩展。响应结果视图随响应头失效。

| 成员 | 语义 |
| --- | --- |
| `validate_configuration(config)` | 只校验不构造：每个子协议须是唯一合法 token，组成的 `Sec-WebSocket-Protocol` 值不超过字段上限；`deflate_.compression_` 中窗口位须在 `8..15`；设置 `client_max_window_bits_` 时 `offer_client_max_window_bits_` 必须为 `true`；`deflate_.deflater_` 经 `validate_websocket_zlib_options()` 校验；生成字段须放入字段节预算。失败抛 `std::invalid_argument` |
| 构造函数 | 执行同样的校验（失败抛 `std::invalid_argument`），然后生成最多 3 个请求字段：`Sec-WebSocket-Version: 13`、有提议时 `Sec-WebSocket-Protocol`、启用压缩时 `Sec-WebSocket-Extensions` |
| `request_fields()` | 上述请求字段，借用本对象；右值重载删除 |
| `validate_fields(fields)` | 只校验 `fields` 中服务端的 `Sec-WebSocket-Protocol` 与 `Sec-WebSocket-Extensions` 选择，不检查状态码或连接专用字段；成功视图借用 `fields`。版本专用的响应校验函数在自己的状态检查后执行同一选择校验 |
| 已删除的 `validate_fields` 重载 | 拒绝临时拥有型容器及字段初始化列表，包括具名列表；结果视图借用字段存储，不能比该存储活得久 |

#### 13.2.3 自由函数

HTTP/1.1 Upgrade 交换期间，调用方拥有 base64 编码的 16 字节随机数 `encoded_key`（恰好 24 字符，须每次握手新生成）、`websocket_client_negotiation` 与应用首部，直到响应校验完成。

| 函数 | 语义 |
| --- | --- |
| `validate_websocket_client_handshake_headers(headers)` | `headers` 采用单次调用同步消费的 [`argument_list<http_header_view>`](#api-borrowed-text-h)（接受 `{...}` 初始化列表与临时连续容器）：拒绝握手或请求写入器自行生成的应用首部（`Host`、分帧字段、`Expect`、`Upgrade` / `Connection` 及任何 `Sec-WebSocket-*`），以及请求写入器会拒绝的任何首部；失败抛 `std::invalid_argument`。与 HTTP 版本无关，可在确定交换版本前调用 |
| `prepare_http1_websocket_client_request(..., headers, head_buffer, source, target_policy)` | 在 `head_buffer` 中写出 `GET target HTTP/1.1` Upgrade 请求头。新建握手省略空查询的 `?`（`/chat?` → `/chat`），保留非空查询和转发请求的原始目标（RFC 6455 §§3、4.1，RFC 9110 §7.7）。`Host` 由 `origin` 生成，附加 `Upgrade: websocket`、`Connection: Upgrade`、`Sec-WebSocket-Key: <encoded_key>`、协商字段与应用首部 `headers`（此处 `headers` 为可留存借用型 [`borrowed_http_headers`](#api-http-header-h)，编译期拒绝 `{...}` 初始化列表与临时拥有型容器，区别于上面的 `validate_websocket_client_handshake_headers`）。返回 [`http1_client_request_prepare_result`](#api-http1-client-request-h)；`encoded_key` 不是 16 字节随机数的规范 base64 编码或 `headers` 含保留首部时返回 `http1_client_request_prepare_error::invalid_header`。其他首部、目标策略与缓冲区错误按 HTTP/1 请求写出器的结果报告。`source` 含义同 [`http_request_field_source`](#api-http1-client-request-h) |
| `validate_http1_websocket_client_response(key, negotiation, response)` | 先按密钥校验 101 响应（状态、`Upgrade`、`Connection`、`Sec-WebSocket-Accept`），再按协商校验服务端选择。结果视图借用 `response`；右值响应头重载删除 |
| `validate_extended_connect_websocket_client_response(negotiation, head, end_stream)` | Extended CONNECT（HTTP/2、HTTP/3）：校验 2xx 最终响应、`end_stream == http_stream_end::keep_open`（若 `end_stream == http_stream_end::end_stream` 则返回 `stream_closed`）、无连接专用字段，再校验选择。结果视图借用 `head`；右值响应头重载删除 |

Extended CONNECT 请求头由连接成员 `submit_websocket_request_head` 发起，见 [`"ruvia/http2_connection.h"`](#api-http2-connection-h) 与 [`"ruvia/http3_connection.h"`](#api-http3-connection-h)。专用入口只接受协商对象提供的 `Sec-WebSocket-*` 字段，避免实际提议与响应校验依据不一致。HTTP/2、HTTP/3 发送 WebSocket 请求时，子协议和扩展列表均不得有空成员；接收时仍忽略合理数量的空成员。

### 13.3 [`"ruvia/websocket_protocol.h"`](../ruvia-http/include/ruvia/websocket_protocol.h)
<a id="api-websocket-protocol-h"></a>

已升级连接上的 Sans-I/O RFC 6455 帧状态机 `websocket_protocol` 及其会话值类型：`permessage-deflate`（RFC 7692）协商与 zlib 参数、事件、输出计划、终止原因与接收存储预算（帧层共享常量、关闭码、opcode 与掩码类型定义于下层叶子头 [`"ruvia/websocket_frame.h"`](#api-websocket-frame-h)，本头公开包含之）。它供服务端与客户端驱动共用，自身不做 I/O。

#### 13.3.1 空闲读阈值与帧层共享词汇

- `websocket_idle_read_bytes`（512）：服务端连接最近帧都较小时，等待下一帧的传输读取大小，用于限制空闲连接持有的读存储；更大的帧按需扩展缓冲。
- 帧层与会话层共用的保留缓冲阈值 `websocket_retained_buffer_bytes`（16 KiB）、受检关闭状态码 `websocket_close_code`、`namespace websocket_close_status`（`normal_closure = 1000`、`going_away = 1001`、`internal_error = 1011`）、`enum class websocket_opcode`（`text`、`binary`、`close`、`ping`、`pong`）以及 `websocket_mask_key` / `websocket_mask_key_generator` 均定义于本头公开包含的下层叶子头 [`"ruvia/websocket_frame.h"`](#api-websocket-frame-h)（完整声明与契约见 [13.6.1](#api-websocket-frame-h)）。角色限制由本连接执行：`1010`（客户端报告服务端未协商所需扩展）只允许客户端发送，服务端 `submit_close` 返回 `invalid_code`；续帧 opcode `0x0` 由连接在分片时自动生成。

#### 13.3.2 `permessage-deflate` 与 zlib 选项

`websocket_compression` 是 RFC 7692 的确切协商结果，两个方向的字典与窗口相互独立；可用 `==` 比较。

| 字段 | 默认值 | 语义 |
| --- | --- | --- |
| `enabled_` | `false` | 是否协商了 `permessage-deflate` |
| `server_no_context_takeover_` | `true` | 服务端发送方向每条消息从空字典开始 |
| `client_no_context_takeover_` | `true` | 客户端发送方向每条消息从空字典开始 |
| `server_max_window_bits_` | 空 | 服务端发送窗口（`8..15`）；省略即 15。是否存在同时决定协商扩展线上参数是否出现 |
| `client_max_window_bits_` | 空 | 客户端发送窗口（`8..15`），省略即 15，同上 |

`websocket_zlib_options` 是本端 deflater 的 zlib 参数，RFC 7692 将其留给发送方：

| 字段 | 默认值 | 合法范围 | 语义 |
| --- | --- | --- | --- |
| `compression_level_` | 6 | `0..9` | zlib 压缩等级 |
| `mem_level_` | 8 | `1..9` | zlib `memLevel`。哈希表与待发缓冲占 `2^(memLevel + 9)` 字节，另加 15 位窗口的 128 KiB 窗口与历史：8 时 128 KiB，4 时 8 KiB（每个 takeover 连接省 120 KiB，压缩率较低） |

只有以 context takeover 协商的方向保留私有 deflater，在该方向第一条压缩消息时创建；无 takeover 的方向（默认）可通过 `websocket_deflate_codec_provider` 从运行时层借用 worker 局部池化编解码器（使用 zlib 默认 `memLevel`），不为每个连接常驻分配编解码状态；`ruvia-http` 本身不维护任何池。

`validate_websocket_zlib_options(config)` 是该结构唯一的范围检查：等级不在 `0..9` 或 `memLevel` 不在 `1..9` 时抛 `std::invalid_argument`。

`websocket_server_deflate_options`（服务端策略）：

| 字段 | 默认值 | 语义 |
| --- | --- | --- |
| `enabled_` | `true` | 是否接受客户端的 `permessage-deflate` 提议 |
| `context_takeover_` | `false` | 显式开启才允许跨消息保留字典。不要在同一字典中混合机密与攻击者可控内容；即使开启，对端请求 no-context-takeover 时仍按独立消息处理 |
| `deflater_` | `{}` | 服务端私有 deflater 的 zlib 参数 |

`websocket_client_deflate_offer`（客户端提议）：

| 字段 | 默认值 | 语义 |
| --- | --- | --- |
| `compression_` | `{}`（不提议） | 提议的扩展参数（RFC 7692 §7.1）；`enabled_` 为真才发送提议 |
| `offer_client_max_window_bits_` | `true` | 追加无值的 `client_max_window_bits`，允许服务端选择客户端窗口（§7.1.2.2）；设置了 `compression_.client_max_window_bits_` 时必须为 `true` |
| `deflater_` | `{}` | 客户端私有 deflater 的 zlib 参数 |

`websocket_deflate_encoder` 与 `websocket_deflate_decoder` 是纯单流 RFC 7692 `permessage-deflate` 编解码器（无内置池化，仅可移动，非线程安全），供运行时层（如 `ruvia-web`）自行池化复用或独立使用：

- `websocket_deflate_encoder(options)`：校验 `window_bits_`（`8..15`）及 `compression_level_`（`0..9`）/`mem_level_`（`1..9`），越界抛 `std::invalid_argument`。`deflate_message(payload, out)` 将整条压缩消息追加至 `out`（不含尾部 `00 00 FF FF`，RFC 7692 §7.2.1）并在返回前自动重置以便复用；`payload` 允许借用 `out` 自身，返回 `false` 表示编解码器失败（中途失败时 `out` 可能已追加部分字节），分配异常以原类型传播。`reset()` 显式重置原生流；`options()` 返回构造选项。
- `websocket_deflate_decoder(window_bits = 15)`：校验 `window_bits`（`8..15`），越界抛 `std::invalid_argument`。`inflate_message(payload, out, message_limit)` 将整条解压结果追加至 `out`（本次追加总量受 `message_limit` 约束，RFC 7692 §7.2.2）并在返回前重置；`payload` 允许借用 `out` 自身，中途返回 `error` 或 `too_large` 时 `out` 可能已追加失败前写出的前缀字节。`BFINAL=1` 块结束后补到字节边界的位必须全为零（RFC 7692 §7.2.1）；非零时解压失败，WebSocket 会话按协议错误 `1002` 处理。未压缩块头中对齐到 `LEN` 前的位仍按 RFC 1951 §3.2.4 忽略。`reset()` 显式重置原生流。
- `websocket_deflate_codec_provider`：可选的外部无-context-takeover 编解码器提供者回调表（`acquire_encoder_` / `release_encoder_` / `acquire_decoder_` / `release_decoder_` 与借用至协议销毁的 `context_`），全部 `noexcept`；`ruvia-http` 不持有池，运行时层可注入每 worker 池。

| `websocket_inflate_status` | 含义 |
| --- | --- |
| `ok` | 解压成功 |
| `error` | 压缩数据非法或编解码器失败 |
| `too_large` | 解压输出超过 `message_limit` |

#### 13.3.3 消息、事件与输出计划

`websocket_message` 是 opcode 与负载视图的零复制组合，可复制，不拥有负载。`borrow(opcode, payload)` 在调用方存储上构造消息，经 `borrowed_text` / `borrowed_bytes` 拒绝直接传入的右值拥有型容器；调用方须保持存储存活且不变，直到视图或借用它的发送操作不再使用。`opcode()`、`text()`（`std::string_view`）与 `bytes()`（`byte_view`）访问负载；`is_text()` / `is_binary()` 判断 opcode 是否为 `text` / `binary`。由连接事件得到的消息，其 `text()` / `bytes()` 借用连接的接收存储，见下文事件借用规则；需要更长寿命时先复制。

`websocket_output_plan` 是连接待发送的传输输出，按 `frame_bytes()` 然后 `borrowed_payload_bytes()` 的顺序写出：

| 成员 | 语义 |
| --- | --- |
| `frame_bytes()` / `frame_text()` | 连接自有输出缓冲中的待发帧头及自有负载字节（分别为 `byte_view` 与 `std::string_view`） |
| `borrowed_payload_bytes()` / `borrowed_payload_text()` | 以 `submit_borrowed_frame()` 提交、按引用排队的负载剩余部分（位于其帧头之后）；否则为空 |
| `size()` | 两者总长，即全部写出后应传给 `consume_output()` 的字节数 |
| `disposition()` | 写完后对传输的处置 |

| `websocket_transport_disposition` | 含义 |
| --- | --- |
| `keep_open` | 写完后保持传输打开 |
| `end_transport` | 写完后结束传输（服务端关闭握手完成、EOF 或终止后）；结束后调用 `commit_transport_end()` |

`websocket_event` 是两种公开驱动与 Sans-I/O 核心共享的协议事件值，恰为以下之一，通过对应访问器取得指针（不匹配返回 `nullptr`）：

| 访问器 | 事件 | 语义 |
| --- | --- | --- |
| `message()` | `websocket_message` | 完整（已重组、已解压、文本已验证 UTF-8）的数据消息 |
| `ping()` | `websocket_ping_event` | 收到 Ping；`text()` / `bytes()` 为其负载。连接已自动排队 Pong |
| `pong()` | `websocket_pong_event` | 收到 Pong；`text()` / `bytes()` 为其负载 |
| `close()` | `websocket_close_event` | 收到对端 Close；`close_code()` 返回强类型 `std::optional<websocket_close_code>`（对端 Close 帧无负载时不合成裸 `1005` 哨兵，直接返回 `std::nullopt`；见 RFC 6455 §5.5.1、§7.1.5）；`reason()` 为 UTF-8 原因 |
| `protocol_error()` | `websocket_protocol_error_event` | 输入违反协议；`close_code()` 返回本端已排队发送的 `websocket_close_code`（`1002`、`1007` 或 `1009`，对应 `termination()`） |
| `transport_end()` | `websocket_transport_end_event` | 连接已到传输结束阶段（关闭握手完成、EOF 或终止），驱动应按 `output_plan()` 收尾 |

关闭码 `1010` 仅供客户端使用（[RFC 6455 §7.4.1](https://www.rfc-editor.org/rfc/rfc6455.html#section-7.4.1)）。服务端收到它时发布状态码和原因，自动应答为空 Close，不回显 `1010`。客户端读到服务端发来的 `1010` 两个状态码字节后立即报告协议错误，不等待或解释原因文本；若尚未发起关闭，排队发送 `1002`，否则不重复发送 Close。

访问器返回的指针借用事件对象，只允许左值调用（右值重载删除）。事件可复制、移动构造，不可赋值。负载与原因视图借用驱动的输入或消息重组存储：下一次 `next_event()`、`feed()` 或向借用输入缓冲追加数据都可能使其失效。

#### 13.3.4 状态枚举

| `websocket_liveness_mode` | 含义 |
| --- | --- |
| `open` | 连接打开，可收发 |
| `awaiting_peer_close` | 本端 Close 已写出，等待对端 Close |
| `awaiting_peer_eof` | 客户端已完成关闭握手，按 RFC 6455 §7.1.1 由服务端先关闭传输：驱动继续读取，`feed()` 忽略输入，`next_event()` 清空输入并释放超过 16 KiB 的输入缓冲，直到 `notify_transport_eof()` 进入传输结束；若长时间无 EOF，客户端可经 `abort()` 先关闭 |
| `inactive` | 连接不再活动（已结束、已终止或编解码器重置失败） |

| `websocket_frame_submit_status` | 含义 |
| --- | --- |
| `accepted` | 帧已排入输出 |
| `not_open` | 连接已不在打开阶段（已发起或收到 Close、已终止） |
| `invalid_opcode` | opcode 不是 `text` / `binary` / `ping` / `pong`，或控制帧带 `final_ = false`（控制帧不可分片，RFC 6455 §5.5） |
| `message_too_large` | 消息累计（未压缩）长度超过上限，或发送非最终文本分片后剩余字节额度不足以补全末尾的 UTF-8 字符。该分片未入队，可重试 |
| `invalid_text_payload` | 文本消息不是合法 UTF-8（跨分片校验） |
| `control_frame_too_large` | Ping / Pong 负载超过 125 字节 |
| `message_in_progress` | 分片数据消息尚未结束，只能提交控制帧或同 opcode 的后续分片 |

| `websocket_close_submit_status` | 含义 |
| --- | --- |
| `accepted` | Close 帧已排入输出，进入关闭阶段 |
| `already_closing` | 关闭握手已在进行 |
| `closed` | 连接已结束 |
| `invalid_code` | 角色不允许该状态码（服务端发送 `1010`） |
| `invalid_reason` | 原因不是合法 UTF-8 |
| `reason_too_large` | 状态码与原因超过 125 字节控制帧负载 |

| `websocket_abort_disposition` | 含义 |
| --- | --- |
| `abort_transport` | 调用方须立即中止传输 |
| `no_transport_action` | 传输已结束，无需动作 |

`websocket_termination` 是本端观察到的会话结束原因，由 `websocket_protocol` 单点记录，先到者获胜：之后的 Close、EOF 或 `abort()` 不覆盖。对端 Close 的状态码属于 close 事件本身。

| 值 | 含义 |
| --- | --- |
| `none` | 会话仍活动 |
| `peer_close` | 对端发起关闭握手 |
| `local_close` | 对端应答了本端发起的关闭握手 |
| `eof` | 传输未经 Close 帧结束（RFC 6455 §7.1.5，对应 1006），含截断帧 |
| `protocol_error` | 帧或消息非法（如未掩码 / 多余掩码、保留 opcode 或位、非法分片或控制帧），本端已发 Close `1002` |
| `invalid_payload_data` | 文本消息或 Close 原因不是 UTF-8，已发 `1007`。未压缩文本分片允许字符跨片；一旦前缀已不可能补全为合法 UTF-8，立即失败，不再处理后续控制帧 |
| `message_too_large` | 帧声明、分片累计、解压后消息或接收存储预算超过接收上限，已发 `1009`。若非最终文本分片末尾是合法的 UTF-8 前缀，但剩余消息额度不足以补全该字符，也立即发 `1009`。对未压缩的最终续帧，收到首字节即可确定补全字符所需的最小载荷；接收缓冲区放不下该帧时不再等待 |
| `timeout` | 驱动期限：心跳 Pong、关闭握手或操作超时（由驱动经 `abort(timeout)` 记录） |
| `aborted` | 本地结束：`abort()`、本地故障或会话拆除 |
| `io_error` | 传输读写失败（由驱动经 `abort(io_error)` 记录） |

| `websocket_output_consume_status` | 含义 |
| --- | --- |
| `pending` | 仍有待写字节 |
| `drained` | 输出已全部确认 |
| `out_of_range` | 确认字节数超过待发总量，状态不变 |

| `websocket_protocol_role` | 含义 |
| --- | --- |
| `server` | 要求入站帧带掩码，出站不掩码 |
| `client` | 要求入站帧不带掩码，出站（含自动 Pong / Close）掩码；需要掩码键生成器 |

| `websocket_feed_status` | 含义 |
| --- | --- |
| `accepted` | 输入已接受（`awaiting_peer_eof` 期间输入被丢弃也返回此值） |
| `inactive` | 连接不再活动，未消费输入 |
| `backpressured` | 待 `next_event()` 处理的字节将超过 `max_buffered_input_bytes_`，未消费任何输入；先取事件或分小块重试 |

`websocket_mask_key` / `websocket_mask_key_generator`（定义于 [`"ruvia/websocket_frame.h"`](#api-websocket-frame-h)）：客户端每次调用必须用密码学安全随机数填充一个新的 4 字节 `std::array<std::byte, 4>` 掩码键并返回 `true`；`context` 被借用，须比连接存活更久。返回 `false` 对传输是致命的：相关操作可能抛异常（`std::runtime_error`），调用方必须中止连接。

#### 13.3.5 帧选项与接收存储预算

- `websocket_frame_options::final_`（默认 `true`）：`false` 发送文本或二进制消息的非最终分片。`compress_`（默认 `true`）：在已协商 `permessage-deflate` 时为消息首帧选择压缩；首帧决定整条消息是否压缩。
- `websocket_receive_storage_budget`：只为输入缓冲之外的接收存储计费。一次 `next_event()` 能连续读完的分片复用输入缓冲，不另占重组预算；需要等更多输入或先交付 Ping / Pong 时，未完成的消息前缀才需要独立保存。重组存储与 `permessage-deflate` 解压输出合并计费，各自受接收消息上限约束。
  `resize_(context, bytes)` 收到该存储的总字节数：在增长之前调用，返回 `false` 拒绝增长；在增长或释放之后再次以实际容量调用，增长后返回 `false` 会丢弃新增存储。被拒绝的增长使该消息按超限失败（Close `1009`，`termination()` 为 `message_too_large`）。除 `next_event()` 外，协议析构时若仍占用额度，也会以 `0` 归还。回调不得抛异常，`context` 须存活至协议析构完成。`resize_` 为空表示不计费。
  分片中已收到合法 Ping 时，即使保存消息前缀超出预算，也先应答同负载 Pong，再发 Close `1009`。读 EOF 后，插入的 Ping / Pong 不再迫使消息前缀移出输入缓冲；继续处理已缓冲的后续分片和 Close，未收到对端 Close 时按异常 EOF 结束（[RFC 6455 §§5.4–5.5、7.1.5](https://www.rfc-editor.org/rfc/rfc6455.html#section-5.4)）。

#### 13.3.6 `struct websocket_protocol_options` 与 `class websocket_protocol`

`websocket_protocol_options`：

| 字段 | 默认值 | 语义 |
| --- | --- | --- |
| `receive_message_limit_` | `limited(default_max_websocket_message_bytes)`（16 MiB） | 接收整条消息的上限，覆盖消息聚合与解压 |
| `send_message_limit_` | `limited(default_max_websocket_message_bytes)`（16 MiB） | 发送整条消息的上限（按压缩前的消息长度计量），独立于 `receive_message_limit_` |
| `compression_` | `websocket_compression{}`（未启用） | 握手协商结果，取自 [`http1_websocket_handshake_plan::compression()`](#api-websocket-handshake-h)、[`websocket_extended_connect_negotiation`](#api-websocket-handshake-common-h) 或 [`websocket_client_negotiation_result_view`](#api-websocket-client-handshake-h)；窗口位不在 `8..15` 时构造抛 `std::invalid_argument` |
| `role_` | `server` | 固定入站掩码校验与出站掩码；非法枚举值构造抛 `std::invalid_argument` |
| `mask_key_generator_` | `nullptr` | 客户端掩码键生成器；`client` 角色为空时构造抛 `std::invalid_argument` |
| `mask_key_context_` | `nullptr` | 传给生成器的借用上下文 |
| `deflater_` | `{}` | 以 context takeover 协商方向的私有 deflater 参数；**无论 `compression_.enabled_` 是否开启，构造时均无条件经 `validate_websocket_zlib_options(deflater_)` 校验**（越界抛 `std::invalid_argument`） |
| `shared_deflate_` | `{}` | 可选的 [`websocket_deflate_codec_provider`](#api-websocket-protocol-h)，用于所有无 context takeover 的压缩方向；其 `context_` 须比连接存活更久，只在连接调用内同步使用。对应回调为空时该方向回退为私有编解码器（在首条压缩消息时创建） |
| `max_buffered_input_bytes_` | `std::nullopt` | `feed()` 后等待 `next_event()` 的字节上限（不含已返回帧占用的部分）；`std::nullopt` 时自动按 `max(receive_message_limit_.maximum().value_or(default_max_websocket_message_bytes), 125) + 14`（饱和计算）推导，保证小消息限额下仍可接收完整控制帧。显式配置使用正整数强类型 [`positive_size`](#api-checked-integer-h)；超出时 `feed()` 返回 `backpressured` 且不消费。若自有输入缓冲连当前单帧也无法容纳，`next_event()` 报 `1009`；调用方可直接追加的借用缓冲不受该单帧限制 |
| `receive_storage_` | `{}` | 接收存储预算，见上节；未设置不计费 |

`websocket_protocol` 是已升级连接的 Sans-I/O RFC 6455 驱动，只能移动（移动构造与移动赋值 `noexcept`）。

- 输入：默认构造的连接拥有自己的输入缓冲，经 `feed()` 输入；以 `http_io_buffer& input` 构造时从调用方缓冲读取，调用方也可在 `next_event()` 前直接向其追加收到的字节；借用缓冲必须比连接存活更久。
- 关闭：收到对端 Close 后，服务端以 `end_transport` 写完最终输出；客户端通常保持传输打开（`awaiting_peer_eof`，期间 `feed()` 与 `next_event()` 丢弃输入），直到 `notify_transport_eof()`。已收到读 EOF 的客户端也以 `end_transport` 写完应答，不重复等待（RFC 6455 §7.1.1）。
- 借用：事件视图在下一次 `feed()`、`next_event()` 或向借用输入缓冲追加之前有效。输出字节在下一次 `next_event()`、`submit_frame()`、`submit_close()`、`consume_output()` 或析构之前有效。输入、读 EOF 与 `abort()` 不使在途写入失效。读 EOF 不解除待写负载的借用义务；`abort()` 或确认没有待发控制帧的异常 EOF 后，`output_plan()` 不再暴露未发字节。
- 线程：单个连接不可并发调用；回调（掩码生成、存储预算）在调用线程同步执行。

| 成员 | 语义 |
| --- | --- |
| 构造函数 | 校验选项：`role_` 不是合法枚举值、`compression_` 窗口位越界、`client` 角色缺少 `mask_key_generator_`，或 `deflater_` 未通过无条件执行的 `validate_websocket_zlib_options()`（`compression_level_` 不在 `0..9` 或 `mem_level_` 不在 `1..9`，即使未启用压缩也校验）时抛 `std::invalid_argument` |
| `feed(input)` | 追加输入（`std::string_view` 或 `byte_view`，复制进连接输入缓冲，仅左值连接可调用）。`input` 可以借用上一事件的负载：回收已消费输入前先取必要快照。返回 [`websocket_feed_status`](#api-websocket-protocol-h) |
| `next_event()` | 解析下一事件：完整消息、Ping、Pong、Close、协议错误或传输结束；输入不足返回 `std::nullopt` 并更新 `needed_input_bytes()`。自动排队 Pong 与 Close 应答；协议违规时排队对应 Close 并返回 `protocol_error()` 事件。只能对左值调用，事件借用连接（`RUVIA_LIFETIMEBOUND`） |
| `needed_input_bytes()` | `next_event()` 读到完整帧头后，返回当前帧仍缺的内容字节数；追加输入后立即扣减。帧头不完整、内容已齐或输入已结束时返回 0。 |
| `output_plan()` | 当前待写输出，见 `websocket_output_plan`；只能对左值调用 |
| `consume_output(bytes)` | 确认传输已写出 `bytes` 字节（先 `frame_bytes()` 后 `borrowed_payload_bytes()`），推进输出游标并计入 `bytes_sent()`；写完全部自有字节时释放超过 16 KiB 保留量的存储。全部输出确认后返回 `drained` 并推进关闭阶段：仅本端 Close 已排队则进入 `awaiting_peer_close`；关闭握手完成时，尚未收到读 EOF 的客户端进入 `awaiting_peer_eof`，其他情况进入传输结束（`output_plan().disposition()` 为 `end_transport`）。传输结束或已关闭后确认 0 字节返回 `drained`。超出待发总量返回 `out_of_range` 且不变 |
| `commit_transport_end()` | 驱动已按 `end_transport` 结束传输后调用，连接进入已关闭状态 |
| `notify_transport_eof()` | 报告读方向 EOF，此后存活检查停止，不再接受新输入或新提交。驱动仍须用 `next_event()` 取尽缓冲的完整事件。写方向仍可用时，按 `end_transport` 写完必发的自动 Pong、已发起的 Close、Close 应答或错误 Close（含部分写出的帧）及先行输出，丢弃后续排队的应用帧，再 `commit_transport_end()`；客户端也不再等 EOF（RFC 6455 §§5.5、7.1，RFC 8441 §5）。缺少对端 Close 且没有已确定的结束原因时记录 `eof`。传输已不可写时用 `abort()`。 |
| `abort(cause)` | 本端中止：记录 `cause`（传 `none` 记为 `aborted`；已有原因保留），返回是否需要中止传输 |
| `liveness_mode()` / `termination()` | 当前存活阶段与首个结束原因 |
| `message_pending()` | 有消息输入未完成：分片消息尚未结束，或缓冲中有 `next_event()` 尚未返回的帧字节；驱动以此为单条消息计完成时限 |
| `bytes_received()` / `bytes_sent()` | RFC 6455 整帧线上字节（帧头、掩码键与负载，`permessage-deflate` 下为压缩后负载，数据帧与控制帧均计）。接收计 `next_event()` 解析的每一帧（被拒绝的帧不计），发送计 `consume_output()` 确认的输出；均饱和于 `std::uint64_t`，不含升级握手与下层分帧开销 |
| `submit_frame(opcode, payload, options)` | 提交一个文本 / 二进制消息帧或 Ping / Pong（支持 `std::string_view` 或 `byte_view` 负载），返回前把负载复制进连接输出 |
| `submit_borrowed_frame(opcode, payload, options)` | 直接接受 `borrowed_text` 或 `borrowed_bytes`（编译期拒绝右值拥有型容器），按引用排队未压缩、未掩码的外部负载：`output_plan()` 在帧头之后以 `borrowed_payload_bytes()` 暴露它；其字节须保持存活不变，直到 `consume_output()` 确认、`abort()` 或析构。掩码帧、压缩帧、借自本连接接收缓冲或与待发输出重叠的负载会复制，后续接收不会改写待发字节 |
| `submit_close(code, reason)` | 排队 Close 帧并进入关闭阶段，返回 [`websocket_close_submit_status`](#api-websocket-protocol-h)；`code` 已由 `websocket_close_code` 保证在受支持集合内 |

`submit_frame` 的分片规则（RFC 6455 §5.4）：数据帧是其消息的一个分片；不延续任何未结束消息的最终帧是整条消息。`final_ = false` 时首帧以 `opcode` 开启消息（`compress_` 选择压缩时带 RSV1），之后同 opcode 的帧作为续帧（opcode 0）发送，最终帧结束消息。Ping、Pong、Close 可插在分片之间；另一 opcode 的数据帧在最终分片前返回 `message_in_progress`，非最终控制帧返回 `invalid_opcode`。整条消息在 deflate 不能缩小时保持不压缩；压缩的分片消息是一条跨分片的 DEFLATE 流，每个分片以 sync flush 结束（RFC 7692 §7.2.1）。文本跨分片边界校验 UTF-8，消息上限覆盖整条消息。被拒绝的帧使已开启消息保持开启。失败的提交保留已排队输出，并丢弃尚未发送的压缩历史；可以重试，除非重置编解码器也失败，此时 `liveness_mode()` 报告 `inactive`。分配失败与掩码键生成失败以异常传播，已排队输出保留。

```cpp
ruvia::websocket_protocol ws({.compression_ = plan.compression()});
if (ws.feed(received) == ruvia::websocket_feed_status::backpressured) { /* 先取事件 */ }
while (auto event = ws.next_event()) {
    if (const auto* message = event->message()) {
        (void)ws.submit_frame(message->opcode(), message->text());  // 回显：复制负载
    } else if (event->transport_end()) {
        break;
    }
}
const auto out = ws.output_plan();
// 写出 out.frame_bytes() 与 out.borrowed_payload_bytes() 后：
(void)ws.consume_output(out.size());
```

### 13.4 [`"ruvia/http_capsule.h"`](../ruvia-http/include/ruvia/http_capsule.h)
<a id="api-http-capsule-h"></a>

RFC 9297 Capsule Protocol 的增量帧解码、Capsule 头编码、`Capsule-Protocol` 字段解析，以及 HTTP Datagram（RFC 9297 §3.5 DATAGRAM Capsule）与 RFC 9298 UDP 负载的收发规划。

#### 13.4.1 编码与 UDP Datagram 工具

| `http_capsule_codec_error` | 含义 |
| --- | --- |
| `value_out_of_range` | 值超过 QUIC 变长整数上限（2^62 - 1） |
| `output_too_small` | 输出缓冲放不下编码 |

- `parse_http_capsule_protocol(value)`：按 RFC 9297 将 `Capsule-Protocol` 解析为 Structured Field Boolean Item（最多 256 个参数，前后只允许 SP）；返回 `true` / `false`，非 Boolean、超限或语法错误返回 `std::nullopt`。
- 生成 `Capsule-Protocol` 时只允许单行布尔项，响应状态必须为 `101` 或 `2xx`，即使值为 `?0` 也一样。接收端将重复行、非布尔值及 `?0` 视为未声明（RFC 9297 §3.4）。实际使用 Capsule 的隧道另受 §3.2 的消息限制。
- `http_datagram_capsule_type`：DATAGRAM Capsule 类型值 `0`。
- `http_udp_datagram_view`：`context_id_` 为 RFC 9298 Context ID，`payload_` 为其后的字节。
- `decode_http_udp_datagram(input)`：从 HTTP Datagram 负载读出 Context ID 变长整数；变长整数不完整返回 `std::nullopt`。`payload_` 借用 `input`。RFC 9298：Context ID 0 承载 UDP 负载，未知 Context ID 由调用方丢弃。
- `encode_http_udp_datagram_prefix(output, context_id = 0)`：把 Context ID 编码到 `output` 开头，返回写入字节数或错误。
- `encode_http_capsule_header(output, type, length)`：写出 Capsule 头（类型与长度两个 QUIC 变长整数），返回写入字节数；任一值越界返回 `value_out_of_range`，空间不足返回 `output_too_small`，失败时不写入。

#### 13.4.2 `class http_capsule_decoder`

`http_capsule_event` 是一次回调交付的片段：`type_` 为 Capsule 类型，`payload_` 为负载片段，`end_capsule_` 为真表示该 Capsule 到此结束（空负载 Capsule 以单次 `{type, {}, true}` 交付）。片段只在回调期间有效：借用 `feed` 输入，或在 `udp_payloads` 模式下首片段（Context ID 字节）借用解码器内部存储。`http_capsule_callback` 为 C 风格回调，第一个参数是调用方上下文。

| `http_capsule_decode_error` | 含义 |
| --- | --- |
| `truncated` | 流在 Capsule 头或负载中途结束 |
| `limit_exceeded` | 保留的 Capsule 超过 `max_capsule_bytes_`，或 `udp_payloads` 模式下 Context ID 0 后的 UDP 负载超过 65527 字节 |
| `callback_failed` | 调用方提供的 Capsule 回调抛出异常 |

`http_capsule_feed_result` 是 [`decode_step`](#api-decode-step-h) 实例，`consumed_bytes()` 为本次消费字节数，结果为以下之一：`decode_need_input`（需要更多输入）、`http_capsule_boundary`（仅 `feed_one()`：一个保留 Capsule 在已消费输入内结束）、`decode_complete`（流在 FIN 处干净结束）、`http_capsule_decode_failure`（失败，见 [通用契约](#2-通用契约)）。

`http_capsule_options::max_capsule_bytes_`（默认 16 MiB）限制被保留的 Capsule 长度；构造时为 `0` 或超过 QUIC 变长整数上限抛 `std::invalid_argument`。被丢弃的 Capsule 无论多长都被跳过。

| `http_capsule_retention` | 含义 |
| --- | --- |
| `all` | 保留全部 Capsule，供通用 Capsule Protocol 读取方处理未知类型 |
| `datagrams` | 只保留 DATAGRAM Capsule（RFC 9297 §3.5） |
| `udp_payloads` | 只保留携带 Context ID 0 的 DATAGRAM；其他 Context ID 被丢弃。读完 ID 即检查 UDP 负载上限 65527 字节（不含变长 ID，RFC 9298 §5），超限时不等待负载。短到放不下 Context ID 的 DATAGRAM 仍被保留，以便读取方按畸形拒绝 |

按 RFC 9297 §3.2，接收方静默跳过不用的 Capsule；被跳过的负载不回调、不缓冲、不受长度上限约束。通常由完成 Capsule 头部的 `feed()` 决定保留策略；若该次调用选择 `udp_payloads` 而 Context ID 尚未读完，则以补齐 Context ID 的调用所选策略为准。

`feed()` / `feed_one()` 收到非法 `retention` 枚举值时抛 `std::invalid_argument`，不消费输入。

`http_capsule_decoder` 是 HTTP/1 隧道的增量解码器：头部状态内联保存，不创建拥有型负载或事件队列。

| 成员 | 语义 |
| --- | --- |
| 构造函数 | 保存配置；`max_capsule_bytes_ == 0` 或越界抛 `std::invalid_argument` |
| `state()` | [`codec_state`](#api-decode-step-h)：活动、已完成或已失败 |
| `reset()` | 以构造时配置开始新的 Capsule 流。回调中重入会抛 `std::logic_error`，因此不再声明为 `noexcept`；需要重置时请等 `feed` / `feed_one` 退出后再调用 |
| `feed(input, end_stream, callback, context, retention)` | `end_stream` 为非法枚举值时抛 `std::invalid_argument`。消费全部 `input`（保留 Capsule 超限时除外），对保留 Capsule 的每个片段在当前调用栈同步调用 `callback`（仅单次调用期间借用 `callback` 与 `context`；允许 `callback == nullptr`，此时跳过回调但照常执行分帧与长度上限校验）。`end_stream == http_stream_end::end_stream` 且全部消费时：处于 Capsule 中途返回 `truncated` 失败，否则进入完成状态返回 `decode_complete`；否则返回 `decode_need_input` |
| `feed_one(...)` | `end_stream` 非法枚举校验与 `callback == nullptr` 规则同 `feed()`；在第一个完整的保留 Capsule 处停止，返回 `http_capsule_boundary`，未消费后缀留给调用方；FIN 只在全部输入消费后才提交，因此恰好在 FIN 处结束的 Capsule 报告边界且解码器已完成。便于拉取式适配器，无需缓冲完整 Capsule 队列 |
| 模板 `feed` / `feed_one`（visitor） | 将 `visitor` 以左值引用包装为同步回调转发到上面的重载；`visitor` 只在该次 `feed` / `feed_one` 调用期间被借用，不留存 |

失败状态、回调重入与异常置毒：失败使解码器进入 `codec_state::failed`，完成（FIN）使其进入 `codec_state::finished`；此后每次调用都重复该结果，`consumed_bytes()` 为 0，不消费输入，直到 `reset()`。失败结果的 `consumed_bytes()` 为失败前已消费的字节。回调在当前线程同步执行：回调中再次调用同一解码器的 `feed` / `feed_one` 抛 `std::logic_error`；回调抛出的异常原样向外传播，并将解码器置入 `codec_state::failed`（错误码记为 `callback_failed`，必须 `reset()` 后方可复用）。非线程安全。

#### 13.4.3 HTTP Datagram 会话与写计划

| `http_datagram_error` | 含义 |
| --- | --- |
| `send_closed` | 发送方向已经 `close_send()` |
| `payload_too_large` | 负载超出上限：`connect_udp` 为 65527 字节（65535 减 8 字节 UDP 头），`raw` 为 Capsule 长度可编码上限 |
| `malformed` | `connect_udp` 接收时 Context ID 变长整数不完整 |
| `invalid_mode` | 发送或接收指定的模式不是 `raw` 或 `connect_udp` |

| `http_datagram_mode` | 含义 |
| --- | --- |
| `raw` | DATAGRAM Capsule 值即 HTTP Datagram 负载原样，包含任何协议专用 Context ID |
| `connect_udp` | RFC 9298 隧道的一个 UDP 包：发送时加 Context ID 0 前缀并限制负载 65527 字节；接收时剥离 Context ID 0，静默丢弃其他 Context ID |

`http_datagram_write_plan` 是会话产出的有效只读输出快照，无公开构造函数（不可默认构造），不暴露可写前缀或长度成员。按 `prefix()` 然后 `payload()` 组成 scatter-gather 写入一个完整 DATAGRAM Capsule：

- `prefix()`：Capsule 头（类型 0 与长度）及 `connect_udp` 下的 Context ID，借用计划自身的内联存储，只允许左值调用（右值重载删除）；计划必须存活且不变，直到传输消费完前缀。
- `payload()`：仍借用调用方原始输入，寿命独立于计划；调用方须保留输入直到写入完成。
- 复制 / 移动计划得到独立的内联前缀与相同的负载借用，不分配、不复制负载。

`http_datagram_session` 表示一个 HTTP Datagram 通道，在协商后构造，不拥有内存或传输；默认收发均打开。CONNECT-UDP 客户端仅在 HTTP/2 及更高版本可于响应前乐观发送，HTTP/1.x 禁止（RFC 9931 §6.3）。`prepare_datagram` / `receive_datagram` 是唯一收发入口，返回的负载借用调用方输入。

**借用约束**：`decode_http_udp_datagram`、`prepare_datagram` 和 `receive_datagram` 拒绝临时拥有型字节容器及字节初始化列表；空 `{}` 仍表示空 `byte_view`。

| 成员 | 语义 |
| --- | --- |
| `close_send()` / `close_receive()` | 关闭发送 / 接收方向（不可重新打开） |
| `prepare_datagram(mode, payload)` | 发送已关闭返回 `send_closed`；超限返回 `payload_too_large`；否则返回写计划 |
| `receive_datagram(mode, input)` | `input` 是完整 DATAGRAM Capsule 值（不含类型与长度）。返回 `input` 内的负载；空 `optional` 表示静默丢弃（接收已关闭，或 `connect_udp` 遇到未知 Context ID）。只有 `connect_udp` 报错：Context ID 畸形为 `malformed`，负载超过 65527 为 `payload_too_large` |

```cpp
ruvia::http_datagram_session session;
const ruvia::byte_view udp_payload = packet;  // 调用方存储（std::span<const std::byte>）
auto planned = session.prepare_datagram(ruvia::http_datagram_mode::connect_udp, udp_payload);
if (planned) {
    // 依次写出 planned->prefix() 与 planned->payload()；写完前保留 planned 与 packet
}
```

Web 层隧道（`http_tunnel`、`http_capsule_stream`）如何使用这些类型见 [ruvia-web](ruvia-web.md)。

### 13.5 [`"ruvia/http_connect_udp.h"`](../ruvia-http/include/ruvia/http_connect_udp.h)
<a id="api-http-connect-udp-h"></a>

RFC 9298 CONNECT-UDP 的目标值类型、默认 URI 模板路径编解码、请求与响应头校验，以及服务端响应规划（HTTP/1.1 GET Upgrade 与 HTTP/2、HTTP/3 Extended CONNECT）。Capsule 与 Datagram 帧见 [`"ruvia/http_capsule.h"`](#api-http-capsule-h)。

#### 13.5.1 目标类型与错误

- `http_connect_udp_target_view`：借用型目标，`host_` 为主机（reg-name 或不带方括号与 zone ID 的 IPv6 字面量），`port_` 为 [`port_number`](#api-ip-address-h)（默认 0）。
- `http_connect_udp_target`：拥有型目标。用 `http_connect_udp_target{std::string(host), port}` 构造，`port` 为受检的 [`port_number`](#api-ip-address-h)（整数可隐式转换，越界在转换处抛 `std::invalid_argument`）；`host_`、`port_` 为公开成员。可复制、移动。

| `http_connect_udp_error` | 含义 |
| --- | --- |
| `invalid_target` | 主机为空、不是合法的 reg-name 或 IPv6，百分号转义错误，模板主机段含未转义的保留字符，或端口为 0 / 非法 |
| `invalid_path` | 路径不符合 `/.well-known/masque/udp/{host}/{port}/` 结构 |
| `invalid_request` | CONNECT-UDP 请求头不合法 |
| `invalid_response` | CONNECT-UDP 响应不合法 |
| `invalid_capsule_protocol` | 发送方要求的 `Capsule-Protocol: ?1` 缺失、非 Boolean、为 `?0` 或重复 |

#### 13.5.2 路径与请求 / 响应校验

发送校验与请求写出共用字段语法、单值字段和字段组合限制，保留转发字段的来源。HTTP/1.1 升级请求不能同时声明 `Connection: close` 或携带冲突的协议声明。

响应规划时合并校验同名字段行。一个认证质询内不能重复参数名，即使分布在多行；不同质询可以各自带 `realm`。

| 函数 | 语义 |
| --- | --- |
| `format_http_connect_udp_path(target)` | 按 RFC 9298 默认 URI 模板生成 `/.well-known/masque/udp/{host}/{port}/`：主机中所有非 unreserved 字节百分号编码（IPv6 的 `:` 编码为 `%3A`）。reg-name 中已有合法转义的 `%` 编码为 `%25`，解析只解开模板这一层；不允许 IPv6 zone ID。端口为十进制。主机非法或端口为 0 返回 `invalid_target`；分配失败抛异常 |
| `parse_http_connect_udp_path(path)` | 逆操作：先验证前缀、两段与结尾 `/`，再百分号解码主机和端口（RFC 9298 §3.1、RFC 6570 §3.2.2）。主机段只允许直接写入 unreserved 字节，`:`、`+`、`;` 等须分别写为 `%3A`、`%2B`、`%3B`。转义不合法、解码后主机非法或端口不是 `1..65535` 的十进制值返回 `invalid_target`；成功返回拥有型目标 |
| `validate_http_connect_udp_request(version, request, target_policy)` | 接收方检查，合法返回空值 `expected`，否则返回 `tl::unexpected(http_connect_udp_error::invalid_request)`。HTTP/1.1：方法 `GET`，`Upgrade` 含 `connect-udp`、`Connection` 含 `upgrade`，有 `Host`；HTTP/2、HTTP/3：方法 `CONNECT`、`protocol_` 为 `connect-udp`、`scheme_` 为 `http` / `https`，不带连接专用字段。均要求非空 `authority_` 与按 `target_policy` 校验的 origin-form `target_`；HTTP/1.0 拒绝。若有 `Host`，HTTP/3 要求与 `authority_` 原始值相同，HTTP/2 按 URI 归一化比较。`connect-udp` token 本身选择 Capsule Protocol，因此 `Capsule-Protocol` 可选，非 Boolean、`?0` 或重复的字段按缺失处理（RFC 9297 §3.4） |
| `content_` / `expectation_` | CONNECT-UDP 请求只能用 `http_request_content_plan::none()`，不允许 `100-continue` 期望、显式零长度、流式或非空正文。隧道数据不是 HTTP 正文（RFC 9297 §3.2）。 |
| `validate_http_connect_udp_request_to_send(version, request, target_policy)` | 本端发出的请求：接收方规则之外，禁止手填 `Expect`，`TE` 须符合请求版本规则。HTTP/1.1 下 `Host` 须与 `authority_` 逐字节相同，包括主机大小写和端口写法（[RFC 9112 §3.2](https://www.rfc-editor.org/rfc/rfc9112.html#section-3.2)）；`TE`、`Keep-Alive` 和 `Proxy-Connection` 须有各自同名的 `Connection` 选项，不得使用 `TE: chunked`。必须恰好一个 `Capsule-Protocol: ?1`（RFC 9297 §3.4 的 SHOULD，对 Ruvia 发送方强制），否则返回 `tl::unexpected(http_connect_udp_error::invalid_capsule_protocol)` |
| `validate_http_connect_udp_response(version, status, headers)` | 客户端校验响应，合法返回空值 `expected`，否则返回 `tl::unexpected(http_connect_udp_error::invalid_response)`：HTTP/1.1 须为 `101`，`Connection` 包含 `Upgrade` 且不含 `close`，仅一行 `Upgrade` 且仅选择一次 `connect-udp`（RFC 9298 §3.3）；HTTP/2、HTTP/3 须为 2xx 且不是 204/205/206（RFC 9297 §3.2 视为畸形），不带 `Upgrade` / `Connection` 或连接专用字段；HTTP/1.0 拒绝 |
| `is_http_connect_udp_upgrade_request(request)` | 只按 HTTP/1.1 `GET` 与 `Upgrade` token 分类是否为 CONNECT-UDP 升级请求；完整校验仍须调用 |
| `validate_http_connect_udp_request(request, target_policy)` | 从已解析的 [`http_request`](#api-http-request-h) 取出方法、协议、scheme、authority、路径与首部，执行上面的接收方检查。仅 HTTP/1.1 可用 `Host` 补足 authority，HTTP/2、HTTP/3 必须显式提供 `:authority`（[RFC 9298 §3.4](https://www.rfc-editor.org/rfc/rfc9298.html#section-3.4)）；absolute-form 目标的查询串非法时返回 `tl::unexpected(http_connect_udp_error::invalid_request)` |
| `prepare_http_connect_udp_response(response, version)` | 面向 HTTP/2 与 HTTP/3 Extended CONNECT：校验应用响应元数据（`version` 须为 `http2` 或 `http3`，状态须为 2xx 且不是 204/205/206，无正文表示，不带 `Upgrade` / `Connection`、`Keep-Alive`、`Proxy-Connection` 及 HTTP/2 禁止字段，否则 `invalid_response`；应用自带的 `Capsule-Protocol` 必须是单个 `?1`，否则 `invalid_capsule_protocol`），缺失时补 `Capsule-Protocol: ?1`。HTTP/1.1 请改用 `prepare_http1_connect_udp_response()` |
| `prepare_http1_connect_udp_response(response)` | 面向 HTTP/1.1 Upgrade CONNECT-UDP：按相同规则校验应用响应元数据（2xx 且非 204/205/206、无正文、有效 `Capsule-Protocol`、不含受控连接与禁止的表示/分帧字段），生成拥有型 [`http1_upgrade_response_head`](#api-http-response-h)（状态 `101 Switching Protocols`，补齐 `Capsule-Protocol: ?1`、`Connection: Upgrade` 与 `Upgrade: connect-udp`），随后交 [`append_http1_response_head()`](#api-http1-server-response-h) 写出。通用 `prepare_http1_upgrade_response_head()` 选择此协议时也遵守相同的握手要求 |

```cpp
auto path = ruvia::format_http_connect_udp_path({.host_ = "2001:db8::1", .port_ = 443});
// *path == "/.well-known/masque/udp/2001%3Adb8%3A%3A1/443/"
auto target = ruvia::parse_http_connect_udp_path(*path);
```

Web 层 CONNECT-UDP 路由与隧道驱动见 [ruvia-web](ruvia-web.md)。

### 13.6 [`"ruvia/websocket_frame.h"`](../ruvia-http/include/ruvia/websocket_frame.h)
<a id="api-websocket-frame-h"></a>

RFC 6455 §5.2–§5.5 底层帧头编解码、共享关闭码/opcode/掩码键原语、原地掩码、Close 载荷校验与 `http_io_buffer` 零拷贝增量读帧原语，供自定义轻量 WebSocket 帧转发器或网关跳过完整会话状态机直接组合使用（不依赖 `websocket_protocol.h`，而由后者单向包含本头）。

#### 13.6.1 共享常量、受检关闭码、opcode 与掩码键

- `websocket_retained_buffer_bytes`（16 KiB）：每个 WebSocket 缓冲（传输输入、待发输出、压缩出站负载、解压入站消息）在排空后保留的容量上限；更大的突发容量在用完后归还。
- `websocket_close_code`：RFC 6455 §7.4 与 IANA WebSocket Close Code 注册表中受支持的线上关闭状态码，继承自 [`checked_integer`](#api-checked-integer-h)（`sizeof(std::uint16_t)` 且可平凡复制，禁止隐式整数转换）。`explicit` 构造在原始整数宽度上校验合法集合 `1000..1003`、`1007..1014`、`3000..4999`（本地哨兵码 `1005` / `1006` 及其他保留码非法，宽整数如 `66536` / `-64536` 不会截断回绕），越界抛 `std::invalid_argument`（`"invalid WebSocket Close status code"`），无异常探测用 `try_from_value(input)`，`value()` 取出 `std::uint16_t`。
- `namespace websocket_close_status`：常用预定义关闭码常量 `normal_closure`（1000，正常关闭）、`going_away`（1001，端点离开）、`internal_error`（1011，端点意外故障）。
- `websocket_opcode`：高层消息与控制帧 opcode（`text = 0x1`、`binary = 0x2`、`close = 0x8`、`ping = 0x9`、`pong = 0xA`；含续帧 `0x0` 的原始线上分类见下节 `websocket_frame_kind`）。
- `websocket_mask_key` / `websocket_mask_key_generator`：4 字节掩码键与客户端掩码键生成回调（回调三要素见 [13.3.4](#api-websocket-protocol-h)）。

#### 13.6.2 帧头编解码、掩码、Close 载荷与增量读帧

| 声明 | 契约 |
| --- | --- |
| `websocket_max_frame_header_bytes`（10）、`websocket_frame_header_bytes` | 未掩码帧头最大编码尺寸（2 字节首部 + 至多 8 字节扩展长度，RFC 6455 §5.2） |
| `websocket_protocol_failure`、`websocket_protocol_failure_close_code(failure)` | 线上帧违规值枚举（`protocol_error = 1002`、`invalid_payload_data = 1007`、`message_too_large = 1009`）及底层 `std::uint16_t` Close 状态码提取函数 |
| `websocket_frame_kind`、`is_websocket_control_frame_kind(kind)` | 含 `continuation = 0x0` 的原始线上帧类型；`is_websocket_control_frame_kind` 对 `>= 0x8`（`close` / `ping` / `pong`）返回 `true` |
| `websocket_frame_masking`、`websocket_frame_read_options`、`websocket_frame_header_options` | 掩码方向（`unmasked` / `masked`）、读帧选项（`.permessage_deflate_ = false`、`.masking_ = unmasked`）与写帧头选项（`.final_ = true`、`.rsv1_ = false`、`.masking_ = unmasked`） |
| `websocket_next_data_frame`、`next_data_frame_`、`prior_payload_bytes_` | 独立读帧默认 `any`。`first` 要求下一数据帧为文本或二进制首帧，`continuation` 要求为续帧；顺序错误读到前两字节即报 `1002`。续帧检查消息上限时计入此前的载荷字节（默认 0）。长度标记或已收到的扩展长度高位足以确定超限时即报 `1009`，无需等齐长度字节。控制帧可穿插且不占消息额度（RFC 6455 §§5.4–5.5、10.4）。 |
| `websocket_frame_start`、`decode_websocket_frame_start(first, second, options)` | 校验前 2 字节的 FIN、RSV1/RSV2/RSV3、MASK 位、opcode 与长度标记。控制帧不得分片或使用 126/127 长度标记，Close 载荷不得恰为 1 字节（RFC 6455 §§5.5、5.5.1）。仅在 `options.permessage_deflate_` 开启且为非续帧数据帧 `text`/`binary` 时接纳 RSV1（RFC 7692 §6.1）。合法时返回只读 `websocket_frame_start`（无公开构造，提供 `kind()`、`final()`、`compressed()`），否则返回 `std::nullopt` |
| `encode_websocket_frame_header(output, opcode_bits, payload_size, options)` | 写出 2 / 4 / 10 字节未含掩码键的帧头（续帧传 `opcode_bits = 0`）。空间不足、长度超过 63 位、非法 opcode、对续帧或控制帧设置 RSV1、控制帧分片或超过 125 字节、Close 载荷恰为 1 字节时返回 `0` 且不写入；若选择 `masked`，调用方随后追加 4 字节掩码键与已掩码载荷 |
| `mask_websocket_payload(payload, mask_key)` | 从掩码偏移 0 起原地异或掩码/解掩码。支持任意对齐，键与载荷重叠时使用写入前的键。支持 SSE2/NEON；x64 在 CPU 和操作系统均支持时可对长帧使用 AVX2，不要求调用方启用 AVX2。 |
| `websocket_close_payload_encode_error`、`websocket_encoded_close_payload`、`encode_websocket_close_payload(code, reason)` | 编码 2 字节大端 `code` + 可选 UTF-8 `reason`（总长上限 125 字节）为内联定长值对象（无公开构造，`bytes() const&` / `text() const&` 均带 `RUVIA_LIFETIMEBOUND` 且 `const&& = delete`）；非法 UTF-8 返回 `invalid_reason`，超 125 字节返回 `reason_too_large` |
| `websocket_close_payload_failure(payload)` | 校验对端发来的 Close 载荷（空载荷合法；1 字节、超过 125 字节或非法状态码返回 `protocol_error`，非 UTF-8 原因返回 `invalid_payload_data`，合法返回 `std::nullopt`） |
| `websocket_frame_view`、`websocket_frame_need_input`、`websocket_frame_read_failure`、`websocket_frame_read_result` | 复用 [`decode_step`](#api-decode-step-h) 单步结果模型：`websocket_frame_need_input::missing_bytes()` 在帧头已完整且未超限时给出尚缺字节数（帧头自身不完整时为 `0`）；`websocket_frame_view` 暴露借用 `buffer` 的已解掩码帧（`kind()`、`text()`、`bytes()`、`final()`、`compressed()`）；`websocket_frame_read_failure` 携带 `websocket_protocol_failure` |
| `consume_websocket_read_frame(buffer, pending_consume)` | 消费上一帧占用的 `pending_consume` 前缀字节并清零 `pending_consume`；`buffer` 排空后按 `websocket_retained_buffer_bytes`（16 KiB）收缩容量 |
| `websocket_try_read_frame(buffer, pending_consume, message_limit, options)` | 先调用 `consume_websocket_read_frame` 释放上一帧，再单遍校验帧头、控制帧 125 字节上限、数据帧 `message_limit`、Close 载荷并原地解掩码。非法 opcode、保留位、控制帧分片及续帧顺序在首字节即可报告 `protocol_error`；控制帧使用 126/127 长度标记或 Close 长度为 1 时在第二字节判错。Close 载荷的前两字节到齐即可报告非法状态码，不等待可选的原因文本。载荷长度须用最短编码（RFC 6455 §5.2）；64 位长度的高六字节全零时不再等待低两字节。成功时将整帧线上字节数写入 `pending_consume`（等于 `consumed_bytes()`），返回的 `websocket_frame_view` 借用 `buffer` 直到下一次调用或 `consume_websocket_read_frame()` |

扩展长度尚未收齐时，若已知高位表明整帧必然超出接收缓冲区可表示的大小，即使消息额度仍有余量，也立即报 `1009`。

Close 状态码的高字节若已排除全部合法取值，立即返回 `protocol_error`，不等待低字节。原因文本的 UTF-8 前缀一旦无法在声明的帧长内补全，即使帧未收齐也立即返回 `invalid_payload_data`。未消费的帧保留线上字节（包括掩码）。调用方应终止连接，不能跳过错误继续通信。

### 13.7 [`"ruvia/websocket_handshake_common.h"`](../ruvia-http/include/ruvia/websocket_handshake_common.h)

WebSocket 使用自己的帧格式。类型化客户端和服务端握手均拒绝生成或接受 `Capsule-Protocol: ?1`，包括附带参数的真值；通过 `submit_request_head` 在本地构造 HTTP/2、HTTP/3 WebSocket 扩展 CONNECT 请求时也不能声明该真值。`?0` 不表示启用 Capsule，仍可使用。接收端将重复行或非布尔值视为未声明（[RFC 9297 §3.4](https://www.rfc-editor.org/rfc/rfc9297.html#section-3.4)）。通用 HTTP 转发仍可保留对端的指示。
<a id="api-websocket-handshake-common-h"></a>

HTTP/1.1 Upgrade 与 RFC 8441 / RFC 9220 Extended CONNECT 共用的 WebSocket 服务端握手选项、错误枚举、错误映射/首部辅助与 Extended CONNECT 协商结果。`http_response` 仅前置声明。[`"ruvia/websocket_handshake.h"`](#api-websocket-handshake-h)、[`"ruvia/http2_connection.h"`](#api-http2-connection-h) 与 [`"ruvia/http3_connection.h"`](#api-http3-connection-h) 均公开包含本头。

#### 13.7.1 服务端握手选项、错误与结果

`websocket_server_handshake_options` 是 HTTP/1.1 Upgrade 与 RFC 8441 / RFC 9220 Extended CONNECT 共用的服务端握手策略：

| 字段 | 默认值 | 语义 |
| --- | --- | --- |
| `supported_subprotocols_` | 空 | 服务端偏好顺序的子协议列表。每项必须是非空、唯一的 HTTP token；按此顺序选择客户端提议中第一个出现者。列表本身无效（非 token 或重复）时不选择任何子协议 |
| `response_headers_` | 空 | 附加响应字段，在返回响应计划前复制。HTTP/1.1 与 Extended CONNECT 均校验字段语法、`Content-Type` 和 `Content-Encoding`，拒绝重复 `Date`、`Content-Type` 等单值字段，允许多行名称各异的 `Set-Cookie`。分帧、连接相关字段与任何 `Sec-WebSocket-*` 字段由握手自身生成，应用提供时抛 `std::invalid_argument`；整个 HTTP/1.1 响应头（含 101 状态行、`Sec-WebSocket-Accept`、协商字段与空行）超过字段节上限时抛 `std::length_error` |
| `deflate_` | 见 [`websocket_server_deflate_options`](#api-websocket-protocol-h) | 服务端 `permessage-deflate` 策略；其 `deflater_` 经 `validate_websocket_zlib_options()` 校验，越界抛 `std::invalid_argument`。客户端在多行 `Sec-WebSocket-Extensions` 中的扩展列表整体校验，按顺序采用第一个可接受的 `permessage-deflate` 提议；列表非法时不启用压缩 |

直接构造 Extended CONNECT WebSocket 请求时，发送方逐项检查 `permessage-deflate` 提议，拒绝未知、重复或取值非法的参数。服务端收到扩展列表时，参数不受支持的提议不参与协商，仍可选择后续合法提议（RFC 7692 §7）。

`websocket_handshake_validation_options` 只影响校验：

| 字段 | 默认值 | 语义 |
| --- | --- | --- |
| `supported_subprotocols_` | 空 | 与 `require_subprotocol_` 联用的服务端支持列表 |
| `require_subprotocol_` | `false` | RFC 6455 §4.2.2 允许只讲特定子协议的服务端拒绝未提议其中任何一个的客户端。为 `true` 时，提议与 `supported_subprotocols_` 无交集的请求返回 `unsupported_subprotocol`；为 `false` 时无交集也接受，响应不带 `Sec-WebSocket-Protocol` |

| `websocket_handshake_error` | 含义 | `make_http_protocol_error()` 结果 |
| --- | --- | --- |
| `invalid_request` | 握手请求不合法：方法、版本、`Connection: Upgrade`、`Upgrade: websocket`、`Sec-WebSocket-Key`（恰好一个、标准 base64 编码的 16 字节随机数，即 24 字符）、扩展或子协议字段语法、需消费的请求正文等任一不满足 | `400`，代码 `invalid_websocket_handshake` |
| `unsupported_version` | `Sec-WebSocket-Version` 语法合法但不是 `13`；畸形版本属于 `invalid_request` | `400`，代码 `unsupported_websocket_version` |
| `unsupported_subprotocol` | `require_subprotocol_` 为真且无共同子协议 | `400`，代码 `unsupported_websocket_subprotocol` |

- `make_http_protocol_error(error)`：将拒绝原因映射为 [`http_protocol_error`](#api-http-protocol-h)，供错误响应使用。
- `apply_websocket_handshake_error_headers(error, response)`：RFC 6455 §4.4 要求拒绝不支持的版本时列出全部支持版本；对 `unsupported_version` 向 `response` 写入 `Sec-WebSocket-Version: 13`，其他错误不修改。应在任何应用错误处理器之后调用，确保该字段不被覆盖。
- `websocket_handshake_validation_result`：一次性校验结果（`tl::expected<void, websocket_handshake_error>`），有值表示接受，否则 `error()` 为拒绝原因。

#### 13.7.2 `class websocket_extended_connect_negotiation`

RFC 8441（HTTP/2）或 RFC 9220（HTTP/3）Extended CONNECT 的 2xx 响应在线上实际提交的协商结果。只能由 [`http2_connection`](#api-http2-connection-h) / [`http3_connection`](#api-http3-connection-h) 的 WebSocket 握手成员构造，无公开构造函数；对象拥有选中子协议的副本。运行时应据此值配置 [`websocket_protocol_options`](#api-websocket-protocol-h)，不要另行重算压缩/子协议组合。

- `subprotocol()` / `take_subprotocol() &&`：选中的子协议，未选中时为空；`subprotocol()` 借用本对象并删除右值重载，`take_subprotocol() &&` 移出内部字符串。
- `compression()`：协商得到的 [`websocket_compression`](#api-websocket-protocol-h)。

---

## 14. 编译期字符串原语

本章覆盖 `ruvia::http` 提供的跨层编译期字符串字面量 NTTP 原语 `"ruvia/fixed_string.h"`。统一声明式模型 `RUVIA_MODEL`（同时覆盖 Web DTO、SQL 实体与 Redis 实体）、JSON/Form 编解码、Schema 与校验原语归属 [`ruvia-web`](ruvia-web.md#web-model)，请求路由绑定中间件见 [ruvia-web `"ruvia/model_binding.h"`](ruvia-web.md#api-model-binding-h)。示例：[../examples/models.cpp](../examples/models.cpp)。

### 14.1 [`"ruvia/fixed_string.h"`](../ruvia-http/include/ruvia/fixed_string.h)
<a id="api-fixed-string-h"></a>

把字符串字面量提升为结构化 C++20 NTTP（`fixed_string<n>`，`n > 0` 含结尾 NUL），用作模型字段名（`m.get<"name">()`）、ORM 列名/关系名与校验消息的统一编译期键。

| 声明 | 契约 |
| --- | --- |
| `requires(n > 0)` 与 `char value_[n]{};` | 编译期约束数组长度至少为 1（至少容纳结尾 `'\0'`）；`value_` 为公开成员以满足 C++20 结构化类型（structural type）可作非类型模板参数（NTTP）的要求 |
| `fixed_string()`、`fixed_string(const char (&text)[n])` 与推导指引 | 默认构造全零填充数组；从长度 `n` 的字符数组字面量复制全部 `n` 字节，并支持 CTAD `fixed_string{"id"}` 推导为 `fixed_string<3>` |
| `size()`、`empty()`、`operator==` | `size()` 为 `n - 1`（不含末尾 NUL），`empty()` 等价于 `n == 1`；跨长度 `operator==` 在 `left_n != right_n` 时编译期恒返回 `false`，同长度逐元素比较全部 `n` 字节 |
| `view() const&`、`data() const&`、`operator std::string_view() const&` | 左值借用视图与零结尾指针（均标 `RUVIA_LIFETIMEBOUND`，对应 `const&& = delete` 编译期拦截临时对象悬垂视图） |
