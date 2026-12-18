#include "db_mock_peer.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <future>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

namespace ruvia::test {

struct backend_startup_peer::impl final {
    using protocol = backend_startup_peer::protocol;
    using after_startup = backend_startup_peer::after_startup;
    using postgres_copy_direction = backend_startup_peer::postgres_copy_direction;
    using postgres_reply = backend_startup_peer::postgres_reply;
    using postgres_parse = backend_startup_peer::postgres_parse;
    using maria_column = backend_startup_peer::maria_column;
    using maria_reply = backend_startup_peer::maria_reply;
    static constexpr std::size_t failed_parse = (std::numeric_limits<std::size_t>::max)();

    struct maria_request final {
        char type_{0};
        std::string text_;
    };
    struct maria_statement final {
        std::size_t params_{0};
        std::vector<std::uint16_t> types_;
    };

    impl(protocol selected, bool defer_auth, after_startup behavior, std::vector<postgres_reply> replies, std::vector<std::vector<postgres_reply>> conn_replies, std::vector<maria_reply> maria_replies, std::size_t connections, bool maria_tracking = true) :
        gate_(io_, asio::steady_timer::time_point::max()),
        defer_authentication_(defer_auth),
        maria_session_tracking_(maria_tracking),
        after_startup_(behavior),
        postgres_replies_(std::move(replies)),
        connection_replies_(std::move(conn_replies)),
        connection_next_(connection_replies_.size(), 0),
        maria_replies_(std::move(maria_replies)),
        startup_ready_(startup_.get_future()),
        idle_close_ready_(idle_close_.get_future()),
        acceptor_(io_, {asio::ip::tcp::v4(), 0}),
        sockets_(make_sockets(io_, (std::max)(connections, connection_replies_.size()))),
        work_(asio::make_work_guard(io_)),
        done_(asio::co_spawn(io_, serve(selected), asio::use_future)),
        thread_([this] {
            io_.run();
        }) {}

    static std::vector<asio::ip::tcp::socket> make_sockets(asio::io_context& io, std::size_t count) {
        std::vector<asio::ip::tcp::socket> sockets;
        sockets.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            sockets.emplace_back(io);
        }
        return sockets;
    }

    static std::uint32_t read_be32(const unsigned char* b) {
        return (std::uint32_t{b[0]} << 24) | (std::uint32_t{b[1]} << 16) | (std::uint32_t{b[2]} << 8) | std::uint32_t{b[3]};
    }
    static void append_be32(std::string& out, std::uint32_t v) {
        for (int s = 24; s >= 0; s -= 8) {
            out.push_back(static_cast<char>((v >> s) & 255));
        }
    }
    static void append_be16(std::string& out, std::uint16_t v) {
        out.push_back(static_cast<char>(v >> 8));
        out.push_back(static_cast<char>(v & 255));
    }
    static void append_le(std::string& out, std::uint64_t v, int width) {
        for (int i = 0; i < width; ++i) {
            out.push_back(static_cast<char>((v >> (8 * i)) & 255));
        }
    }
    static void pg_msg(std::string& out, char type, std::string_view payload) {
        out.push_back(type);
        append_be32(out, static_cast<std::uint32_t>(payload.size() + 4));
        out.append(payload);
    }
    static void maria_pkt(std::string& out, std::string_view payload, unsigned char seq) {
        append_le(out, payload.size(), 3);
        out.push_back(static_cast<char>(seq));
        out.append(payload);
    }
    static void maria_lenenc(std::string& out, std::uint64_t v) {
        if (v < 251) {
            out.push_back(static_cast<char>(v));
            return;
        }
        const auto [marker, w] = v < 65536 ? std::pair{'\xfc', 2} : std::pair{'\xfe', 8};
        out.push_back(marker);
        append_le(out, v, w);
    }
    static std::uint64_t maria_uint(std::string_view b, std::size_t off, std::size_t w) {
        if (off + w > b.size()) {
            throw std::runtime_error("truncated MariaDB integer");
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < w; ++i) {
            v |= std::uint64_t{static_cast<unsigned char>(b[off + i])} << (8 * i);
        }
        return v;
    }

    [[nodiscard]] bool hold_active(std::size_t hold) const {
        return hold != 0 && std::ranges::find(released_holds_, hold) == released_holds_.end();
    }
    template <typename reply_type>
    [[nodiscard]] bool held(const reply_type& r) const {
        return (r.deferred_ && !replies_released_) || hold_active(r.hold_);
    }
    asio::awaitable<void> wait_gate() {
        std::error_code ignored;
        co_await gate_.async_wait(asio::redirect_error(asio::use_awaitable, ignored));
    }
    asio::awaitable<void> wait_for_authentication() {
        if (++startup_count_ == 1) {
            startup_.set_value();
        }
        if (defer_authentication_) {
            co_await wait_gate();
        }
    }
    void close_idle_connection(asio::ip::tcp::socket& socket) {
        socket.close();
        if (!idle_closed_) {
            idle_closed_ = true;
            idle_close_.set_value();
        }
    }

    // --- PostgreSQL wire protocol ---
    asio::awaitable<void> postgres_startup(asio::ip::tcp::socket& socket) {
        for (;;) {
            std::array<unsigned char, 4> len{};
            co_await asio::async_read(socket, asio::buffer(len), asio::use_awaitable);
            const auto size = read_be32(len.data());
            if (size < 8 || size > 65536) {
                throw std::runtime_error("invalid PostgreSQL startup length");
            }
            std::vector<unsigned char> body(size - 4);
            co_await asio::async_read(socket, asio::buffer(body), asio::use_awaitable);
            const auto code = read_be32(body.data());
            if (code == 80877102) {
                std::error_code ignored;
                socket.close(ignored);
                co_return;
            }
            if (code == 80877103 || code == 80877104) {
                const char no = 'N';
                co_await asio::async_write(socket, asio::buffer(&no, 1), asio::use_awaitable);
                continue;
            }
            break;
        }
        co_await wait_for_authentication();
        if (closing_) {
            co_return;
        }
        std::string resp;
        pg_msg(resp, 'R', std::string(4, '\0'));
        for (const auto& [k, v] : std::array{std::pair{"server_version", "16.6"}, std::pair{"server_encoding", "UTF8"}, std::pair{"client_encoding", "UTF8"}, std::pair{"DateStyle", "ISO, MDY"}, std::pair{"integer_datetimes", "on"}, std::pair{"standard_conforming_strings", "on"}, std::pair{"TimeZone", "UTC"}}) {
            std::string p(k);
            p.push_back('\0');
            p.append(v).push_back('\0');
            pg_msg(resp, 'S', p);
        }
        std::string key;
        append_be32(key, 1);
        append_be32(key, 2);
        pg_msg(resp, 'K', key);
        pg_msg(resp, 'Z', "I");
        co_await asio::async_write(socket, asio::buffer(resp), asio::use_awaitable);
    }

    static std::pair<std::string, std::size_t> text_at(const std::vector<unsigned char>& body, std::size_t start) {
        for (auto i = start; i < body.size(); ++i) {
            if (body[i] == 0) {
                return {std::string(reinterpret_cast<const char*>(body.data()) + start, i - start), i + 1};
            }
        }
        throw std::runtime_error("unterminated PostgreSQL string");
    }

    void record_postgres_parse(const std::vector<unsigned char>& body, std::map<std::string, std::size_t>& stmts, bool fails) {
        auto [name, qstart] = text_at(body, 0);
        auto [sql, off] = text_at(body, qstart);
        if (off + 2 > body.size()) {
            throw std::runtime_error("truncated PostgreSQL Parse parameter count");
        }
        const auto count = (std::size_t{body[off]} << 8) | std::size_t{body[off + 1]};
        off += 2;
        if (off + count * 4 != body.size()) {
            throw std::runtime_error("invalid PostgreSQL Parse parameter types");
        }
        postgres_parse parsed;
        parsed.sql_ = std::move(sql);
        for (std::size_t i = 0; i < count; ++i, off += 4) {
            parsed.parameter_types_.push_back(read_be32(body.data() + off));
        }
        if (!name.empty() && stmts.contains(name) && stmts.at(name) != failed_parse) {
            throw std::runtime_error("PostgreSQL Parse reuses a prepared statement name");
        }
        postgres_parses_.push_back(std::move(parsed));
        stmts[name] = fails ? failed_parse : postgres_parses_.size() - 1;
    }

    [[nodiscard]] bool record_postgres_bind(const std::vector<unsigned char>& body, const std::map<std::string, std::size_t>& stmts) {
        auto [name, off] = text_at(body, text_at(body, 0).second);
        const auto it = stmts.find(name);
        if (it == stmts.end()) {
            throw std::runtime_error("PostgreSQL Bind names no prepared statement");
        }
        if (it->second == failed_parse) {
            return false;
        }
        const std::string_view bytes(reinterpret_cast<const char*>(body.data()), body.size());
        const auto read_u16 = [&] {
            if (body.size() - off < 2) {
                throw std::runtime_error("truncated PostgreSQL Bind count");
            }
            const auto v = (std::size_t{body[off]} << 8) | body[off + 1];
            off += 2;
            return v;
        };
        const auto fmts = read_u16();
        if (fmts > (body.size() - off) / 2) {
            throw std::runtime_error("truncated PostgreSQL Bind formats");
        }
        off += fmts * 2;
        const auto count = read_u16();
        auto& vals = postgres_parses_[it->second].parameter_values_;
        for (std::size_t i = 0; i < count; ++i) {
            if (body.size() - off < 4) {
                throw std::runtime_error("truncated PostgreSQL Bind length");
            }
            const auto len = read_be32(body.data() + off);
            off += 4;
            if (len == (std::numeric_limits<std::uint32_t>::max)()) {
                vals.emplace_back(std::nullopt);
            } else {
                if (len > body.size() - off) {
                    throw std::runtime_error("truncated PostgreSQL Bind value");
                }
                vals.emplace_back(bytes.substr(off, len));
                off += len;
            }
        }
        return true;
    }

    asio::awaitable<std::optional<std::string>> postgres_flight(asio::ip::tcp::socket& socket, const postgres_reply* r, std::map<std::string, std::size_t>& stmts) {
        std::string msgs;
        for (;;) {
            std::array<unsigned char, 5> hdr{};
            co_await asio::async_read(socket, asio::buffer(hdr), asio::use_awaitable);
            const auto size = read_be32(hdr.data() + 1);
            if (size < 4 || size > 65536) {
                throw std::runtime_error("invalid PostgreSQL message length");
            }
            std::vector<unsigned char> body(size - 4);
            co_await asio::async_read(socket, asio::buffer(body), asio::use_awaitable);
            auto type = static_cast<char>(hdr[0]);
            if (type == 'X') {
                co_return std::nullopt;
            }
            if (type == 'P') {
                record_postgres_parse(body, stmts, r != nullptr && r->parse_fails_);
            } else if (type == 'B' && !record_postgres_bind(body, stmts)) {
                type = 'b';
            } else if (type == 'C' && !body.empty() && body[0] == 'S') {
                stmts.erase(text_at(body, 1).first);
            }
            msgs.push_back(type);
            if (type == 'S') {
                co_return msgs;
            }
        }
    }

    static void pg_error(std::string& resp, const postgres_reply& r) {
        std::string f;
        for (const auto& [code, val] : std::array{std::pair{'S', std::string_view("ERROR")}, std::pair{'C', std::string_view(r.sql_state_)}, std::pair{'M', std::string_view(r.error_)}, std::pair{'R', std::string_view(r.routine_)}}) {
            if (!val.empty()) {
                f.push_back(code);
                f.append(val).push_back('\0');
            }
        }
        f.push_back('\0');
        pg_msg(resp, 'E', f);
    }

    static void pg_flight_response(std::string& resp, std::string_view msgs, const postgres_reply& r, bool complete = true, bool include_ready = true) {
        const auto ready = [&] {
            if (include_ready && !r.disconnect_before_ready_) {
                pg_msg(resp, 'Z', std::string_view(&r.status_, 1));
            }
        };
        for (const char type : msgs) {
            switch (type) {
                case 'C':
                    pg_msg(resp, '3', {});
                    break;
                case 'P':
                    if (r.parse_fails_) {
                        pg_error(resp, r);
                        ready();
                        return;
                    }
                    pg_msg(resp, '1', {});
                    break;
                case 'b': {
                    pg_error(resp, {.error_ = "prepared statement does not exist", .sql_state_ = "26000", .routine_ = "FetchPreparedStatement"});
                    ready();
                    return;
                }
                case 'B':
                    if (!r.error_.empty() && !r.sync_fails_) {
                        pg_error(resp, r);
                        ready();
                        return;
                    }
                    pg_msg(resp, '2', {});
                    break;
                case 'D':
                    if (r.copy_ != postgres_copy_direction::none) {
                        break;
                    }
                    if (r.column_.empty() && r.columns_.empty()) {
                        pg_msg(resp, 'n', {});
                        break;
                    }
                    {
                        std::string desc;
                        const auto cols = r.columns_.empty() ? std::span<const std::string>(&r.column_, 1) : std::span<const std::string>(r.columns_);
                        append_be16(desc, static_cast<std::uint16_t>(cols.size()));
                        for (const auto& c : cols) {
                            desc.append(c).push_back('\0');
                            append_be32(desc, 0);
                            append_be16(desc, 0);
                            append_be32(desc, r.type_);
                            append_be16(desc, 0xffff);
                            append_be32(desc, 0xffffffff);
                            append_be16(desc, 0);
                        }
                        pg_msg(resp, 'T', desc);
                    }
                    break;
                case 'E':
                    if (r.copy_ != postgres_copy_direction::none) {
                        std::string copy(1, '\0');
                        append_be16(copy, 1);
                        append_be16(copy, 0);
                        pg_msg(resp, r.copy_ == postgres_copy_direction::input ? 'G' : 'H', copy);
                        return;
                    }
                    for (std::size_t i = 0; i < r.rows_.size(); ++i) {
                        const bool null = i < r.null_rows_.size() && r.null_rows_[i];
                        std::string row;
                        append_be16(row, 1);
                        append_be32(row, null ? (std::numeric_limits<std::uint32_t>::max)() : static_cast<std::uint32_t>(r.rows_[i].size()));
                        if (!null) {
                            row.append(r.rows_[i]);
                        }
                        pg_msg(resp, 'D', row);
                        if (!complete) {
                            return;
                        }
                    }
                    for (const auto& vals : r.values_) {
                        std::string row;
                        append_be16(row, static_cast<std::uint16_t>(vals.size()));
                        for (const auto& v : vals) {
                            append_be32(row, static_cast<std::uint32_t>(v.size()));
                            row.append(v);
                        }
                        pg_msg(resp, 'D', row);
                        if (!complete) {
                            return;
                        }
                    }
                    if (!complete) {
                        return;
                    }
                    pg_msg(resp, 'C', r.command_ + '\0');
                    break;
                case 'S':
                    if (r.sync_fails_) {
                        pg_error(resp, r);
                    }
                    ready();
                    break;
                default:
                    break;
            }
        }
    }

    asio::awaitable<bool> postgres_script(asio::ip::tcp::socket& socket, std::vector<postgres_reply>& replies, std::size_t& next, std::map<std::string, std::size_t>& stmts) {
        while (next < replies.size()) {
            const auto& r = replies[next];
            std::vector<std::string> flights;
            while (flights.size() < (std::max<std::size_t>)(r.batch_, 1)) {
                const auto idx = next + flights.size();
                auto msgs = co_await postgres_flight(socket, idx < replies.size() ? &replies[idx] : nullptr, stmts);
                if (!msgs) {
                    co_return false;
                }
                flights.push_back(std::move(*msgs));
            }
            std::size_t prefix = 0;
            if (r.first_row_before_hold_ || r.ready_after_hold_) {
                if (flights.size() != 1 || (r.first_row_before_hold_ && r.rows_.empty() && r.values_.empty())) {
                    throw std::invalid_argument("invalid split PostgreSQL reply");
                }
                std::string first;
                pg_flight_response(first, flights.front(), r, !r.first_row_before_hold_, !r.ready_after_hold_);
                co_await asio::async_write(socket, asio::buffer(first), asio::use_awaitable);
                prefix = first.size();
            }
            while (held(r) && !closing_) {
                co_await wait_gate();
            }
            if (closing_) {
                co_return false;
            }
            if (r.drop_) {
                ++next;
                socket.close();
                co_return true;
            }
            std::string resp;
            for (const auto& msgs : flights) {
                if (next == replies.size()) {
                    break;
                }
                pg_flight_response(resp, msgs, replies[next++]);
            }
            co_await asio::async_write(socket, asio::buffer(resp.data() + prefix, resp.size() - prefix), asio::use_awaitable);
            if (r.disconnect_before_ready_) {
                socket.close();
                co_return true;
            }
            if (r.close_after_) {
                close_idle_connection(socket);
                co_return true;
            }
        }
        co_return false;
    }

    // --- MariaDB wire protocol ---
    static asio::awaitable<std::pair<unsigned char, std::string>> read_maria_packet(asio::ip::tcp::socket& socket, std::size_t max_size = 0) {
        std::array<unsigned char, 4> hdr{};
        co_await asio::async_read(socket, asio::buffer(hdr), asio::use_awaitable);
        const auto size = std::size_t{hdr[0]} | (std::size_t{hdr[1]} << 8) | (std::size_t{hdr[2]} << 16);
        if (max_size != 0 && size > max_size) {
            throw std::runtime_error("invalid MariaDB packet length");
        }
        std::string payload(size, '\0');
        if (size != 0) {
            co_await asio::async_read(socket, asio::buffer(payload), asio::use_awaitable);
        }
        co_return std::pair{hdr[3], std::move(payload)};
    }

    static asio::awaitable<void> send_maria_packet(asio::ip::tcp::socket& socket, std::string_view payload, unsigned char seq) {
        std::string out;
        maria_pkt(out, payload, seq);
        co_await asio::async_write(socket, asio::buffer(out), asio::use_awaitable);
    }

    static std::string maria_ok(std::uint64_t affected, std::uint64_t insert_id, std::uint16_t status, const std::vector<std::pair<std::string, std::string>>& tracked = {}) {
        std::string pkt(1, '\0');
        maria_lenenc(pkt, affected);
        maria_lenenc(pkt, insert_id);
        append_le(pkt, tracked.empty() ? status : (status | 0x4000U), 2);
        pkt.append(2, '\0');
        if (!tracked.empty()) {
            std::string changes;
            for (const auto& [k, v] : tracked) {
                std::string item;
                maria_lenenc(item, k.size());
                item.append(k);
                maria_lenenc(item, v.size());
                item.append(v);
                changes.push_back('\0');
                maria_lenenc(changes, item.size());
                changes.append(item);
            }
            maria_lenenc(pkt, 0);
            maria_lenenc(pkt, changes.size());
            pkt.append(changes);
        }
        return pkt;
    }

    static void maria_col_def(std::string& resp, const maria_column& def, unsigned char& seq) {
        std::string col;
        for (const std::string_view part : {std::string_view("def"), {}, {}, {}, std::string_view(def.name_), {}}) {
            col.push_back(static_cast<char>(part.size()));
            col.append(part);
        }
        col.push_back('\x0c');
        col.append((def.type_ >= 0xf5 && (def.flags_ & 128) == 0) ? std::string_view("\x2d\0", 2) : std::string_view("\x3f\0", 2));
        append_le(col, def.length_, 4);
        col.push_back(static_cast<char>(def.type_));
        append_le(col, def.flags_, 2);
        col.push_back(static_cast<char>(def.decimals_));
        col.append(2, '\0');
        maria_pkt(resp, col, seq++);
    }

    static std::vector<maria_column> maria_columns(const maria_reply& r) {
        if (!r.columns_.empty()) {
            return r.columns_;
        }
        return r.column_.empty() ? std::vector<maria_column>{} : std::vector<maria_column>{{.name_ = r.column_}};
    }

    asio::awaitable<void> maria_startup(asio::ip::tcp::socket& socket) {
        std::string greeting(1, '\x0a');
        greeting.append("8.0.0-test", 11).append("\x01\0\0\0", 4).append("12345678\0", 9).append("\x05\xa2", 2).push_back('\x2d');
        greeting.append("\x02\0", 2).push_back(maria_session_tracking_ ? '\x8a' : '\x0a');
        greeting.push_back('\0');
        greeting.push_back('\x15');
        greeting.append(10, '\0').append("abcdefghijkl\0", 13).append("mysql_native_password", 22);
        co_await send_maria_packet(socket, greeting, 0);
        const auto [seq, handshake] = co_await read_maria_packet(socket, 65536);
        (void)handshake;
        co_await wait_for_authentication();
        if (closing_) {
            co_return;
        }
        co_await send_maria_packet(socket, std::string_view("\0\0\0\x02\0\0\0", 7), static_cast<unsigned char>(seq + 1));
        const auto read_setup = [&]() -> asio::awaitable<std::optional<std::string>> {
            auto [s, body] = co_await read_maria_packet(socket, 65536);
            (void)s;
            if (body.empty()) {
                throw std::runtime_error("invalid MariaDB startup query length");
            }
            if (body == "\x01") {
                socket.close();
                co_return std::nullopt;
            }
            co_return std::move(body);
        };
        const auto tz = co_await read_setup();
        if (!tz) {
            co_return;
        }
        if (*tz != "\x03SET time_zone = '+00:00'") {
            throw std::runtime_error("MariaDB client did not set session time_zone to UTC");
        }
        co_await send_maria_packet(socket, maria_ok(0, 0, 2), 1);
        if (!maria_session_tracking_) {
            co_return;
        }
        const auto tracking = co_await read_setup();
        if (!tracking) {
            co_return;
        }
        constexpr std::string_view start = "\x03SET SESSION session_track_system_variables = '", end = "', session_track_schema = ON";
        if (!tracking->starts_with(start) || !tracking->ends_with(end) || tracking->find("sql_mode,") == std::string::npos || tracking->find('*') != std::string::npos) {
            throw std::runtime_error("MariaDB client did not turn on session tracking first");
        }
        ++maria_session_setups_;
        const auto tracked = tracking->substr(start.size(), tracking->size() - start.size() - end.size());
        co_await send_maria_packet(socket, maria_ok(0, 0, 2, {{"session_track_schema", "ON"}, {"session_track_system_variables", tracked}}), 1);
    }

    std::string maria_execution(std::string_view payload) {
        const auto id = static_cast<std::uint32_t>(maria_uint(payload, 0, 4));
        const auto it = maria_statements_.find(id);
        if (it == maria_statements_.end()) {
            throw std::runtime_error("MariaDB execute names no prepared statement");
        }
        auto& st = it->second;
        std::string logged = "execute:" + std::to_string(id) + ":";
        std::size_t off = 9;
        if (st.params_ == 0) {
            return logged;
        }
        const auto bitmap = off;
        off += (st.params_ + 7) / 8;
        if (maria_uint(payload, off++, 1) != 0) {
            st.types_.clear();
            for (std::size_t i = 0; i < st.params_; ++i, off += 2) {
                st.types_.push_back(static_cast<std::uint16_t>(maria_uint(payload, off, 2)));
            }
        }
        const auto pad = [&](std::uint64_t v, std::size_t w) {
            std::array<char, 16> d{};
            const auto n = static_cast<std::size_t>(std::to_chars(d.data(), d.data() + d.size(), v).ptr - d.data());
            if (n < w) {
                logged.append(w - n, '0');
            }
            logged.append(d.data(), n);
        };
        for (std::size_t i = 0; i < st.params_; ++i) {
            if (i != 0) {
                logged.push_back(',');
            }
            if ((maria_uint(payload, bitmap + i / 8, 1) & (std::uint64_t{1} << (i % 8))) != 0) {
                logged.append("null");
                continue;
            }
            const auto type = st.types_.at(i);
            switch (type & 0xff) {
                case 0x08: {
                    const auto v = maria_uint(payload, off, 8);
                    off += 8;
                    logged.append((type & 0x8000) != 0 ? "u:" + std::to_string(v) : "i:" + std::to_string(static_cast<std::int64_t>(v)));
                    break;
                }
                case 0x05: {
                    const auto bits = maria_uint(payload, off, 8);
                    off += 8;
                    double v = 0;
                    std::memcpy(&v, &bits, sizeof(v));
                    std::array<char, 32> buf{};
                    logged.append("d:").append(buf.data(), std::to_chars(buf.data(), buf.data() + buf.size(), v).ptr);
                    break;
                }
                case 0x01:
                    logged.append("t:" + std::to_string(maria_uint(payload, off++, 1)));
                    break;
                case 0x0a:
                case 0x0c: {
                    const auto len = static_cast<std::size_t>(maria_uint(payload, off++, 1));
                    if ((len != 0 && len != 4 && len != 7 && len != 11) || off + len > payload.size()) {
                        throw std::runtime_error("invalid MariaDB temporal value");
                    }
                    logged.append("dt:");
                    if (len == 0) {
                        logged.append("0000-00-00");
                    } else {
                        pad(maria_uint(payload, off, 2), 4);
                        logged.push_back('-');
                        pad(maria_uint(payload, off + 2, 1), 2);
                        logged.push_back('-');
                        pad(maria_uint(payload, off + 3, 1), 2);
                        if (len >= 7) {
                            logged.push_back('T');
                            pad(maria_uint(payload, off + 4, 1), 2);
                            logged.push_back(':');
                            pad(maria_uint(payload, off + 5, 1), 2);
                            logged.push_back(':');
                            pad(maria_uint(payload, off + 6, 1), 2);
                            if (len == 11) {
                                logged.push_back('.');
                                pad(maria_uint(payload, off + 7, 4), 6);
                            }
                        }
                    }
                    off += len;
                    break;
                }
                default: {
                    auto len = maria_uint(payload, off++, 1);
                    if (len == 0xfc) {
                        len = maria_uint(payload, off, 2);
                        off += 2;
                    }
                    logged.append("s:").append(payload.substr(off, static_cast<std::size_t>(len)));
                    off += static_cast<std::size_t>(len);
                    break;
                }
            }
        }
        return logged;
    }

    asio::awaitable<std::optional<maria_request>> maria_command(asio::ip::tcp::socket& socket) {
        const auto [seq, cmd] = co_await read_maria_packet(socket);
        if (cmd.empty() || seq != 0) {
            throw std::runtime_error("invalid MariaDB command packet");
        }
        maria_request req{cmd[0], cmd.substr(1)};
        switch (req.type_) {
            case '\x01':
                co_return std::nullopt;
            case '\x03':
                maria_queries_.push_back(req.text_);
                maria_commands_.push_back("query:" + req.text_);
                break;
            case '\x16':
                maria_commands_.push_back("prepare:" + req.text_);
                break;
            case '\x17':
                maria_commands_.push_back(maria_execution(req.text_));
                break;
            case '\x19':
                maria_commands_.push_back("close:" + std::to_string(maria_uint(req.text_, 0, 4)));
                break;
            case '\x1a':
                maria_commands_.push_back("reset:" + std::to_string(maria_uint(req.text_, 0, 4)));
                break;
            default:
                throw std::runtime_error("unexpected MariaDB command");
        }
        co_return req;
    }

    void maria_prepared(std::string& resp, std::string_view sql, const maria_reply* exec) {
        const auto id = ++maria_statement_ids_;
        const auto params = static_cast<std::size_t>(std::ranges::count(sql, '?'));
        maria_statements_[id] = maria_statement{params, {}};
        const auto cols = exec == nullptr ? std::vector<maria_column>{} : maria_columns(*exec);
        unsigned char seq = 1;
        std::string pkt(1, '\0');
        append_le(pkt, id, 4);
        append_le(pkt, cols.size(), 2);
        append_le(pkt, params, 2);
        pkt.append(3, '\0');
        maria_pkt(resp, pkt, seq++);
        constexpr std::string_view eof("\xfe\0\0\x02\0", 5);
        if (params != 0) {
            for (std::size_t i = 0; i < params; ++i) {
                maria_col_def(resp, {.name_ = "?"}, seq);
            }
            maria_pkt(resp, eof, seq++);
        }
        if (!cols.empty()) {
            for (const auto& c : cols) {
                maria_col_def(resp, c, seq);
            }
            maria_pkt(resp, eof, seq++);
        }
    }

    static void maria_response(std::string& resp, const maria_reply& r, bool binary, std::vector<std::pair<std::size_t, std::size_t>>& holds) {
        unsigned char seq = 1;
        const auto send_err = [&] {
            std::string pkt(1, '\xff');
            append_le(pkt, r.code_, 2);
            pkt.push_back('#');
            pkt.append(r.sql_state_).append(r.error_);
            maria_pkt(resp, pkt, seq++);
        };
        if (!r.error_.empty() && !r.error_after_rows_) {
            send_err();
            return;
        }
        const auto cols = binary ? maria_columns(r) : maria_columns({.column_ = r.column_});
        if (cols.empty()) {
            maria_pkt(resp, maria_ok(r.affected_rows_, r.insert_id_, r.status_, r.tracked_), seq++);
            return;
        }
        std::string count;
        maria_lenenc(count, cols.size());
        maria_pkt(resp, count, seq++);
        for (const auto& c : cols) {
            maria_col_def(resp, c, seq);
        }
        auto make_eof = [](std::uint16_t status) {
            std::string eof("\xfe\0\0", 3);
            append_le(eof, status, 2);
            return eof;
        };
        maria_pkt(resp, make_eof(r.status_), seq++);
        if (binary && !r.columns_.empty()) {
            for (const auto& vals : r.binary_rows_) {
                std::string row(1, '\0');
                row.append((cols.size() + 9) / 8, '\0');
                for (std::size_t i = 0; i < vals.size(); ++i) {
                    if (!vals[i]) {
                        row[1 + (i + 2) / 8] = static_cast<char>(row[1 + (i + 2) / 8] | (1 << ((i + 2) % 8)));
                    } else {
                        row.append(*vals[i]);
                    }
                }
                maria_pkt(resp, row, seq++);
            }
        } else {
            for (std::size_t i = 0; i < r.rows_.size(); ++i) {
                const bool null = i < r.null_rows_.size() && r.null_rows_[i];
                std::string row;
                if (binary) {
                    row.push_back('\0');
                    row.push_back(null ? '\x04' : '\0');
                }
                if (null) {
                    if (!binary) {
                        row.push_back('\xfb');
                    }
                } else {
                    maria_lenenc(row, r.rows_[i].size());
                    row.append(r.rows_[i]);
                }
                maria_pkt(resp, row, seq++);
            }
        }
        if (r.error_after_rows_) {
            send_err();
            return;
        }
        if (r.row_end_hold_ != 0) {
            holds.emplace_back(resp.size(), r.row_end_hold_);
        }
        maria_pkt(resp, make_eof(static_cast<std::uint16_t>(r.procedure_ ? (r.status_ | 8U) : r.status_)), seq++);
        if (r.procedure_) {
            if (r.procedure_status_hold_ != 0) {
                holds.emplace_back(resp.size(), r.procedure_status_hold_);
            }
            maria_pkt(resp, maria_ok(0, 0, r.status_), seq++);
        }
    }

    asio::awaitable<bool> maria_local_infile(asio::ip::tcp::socket& socket, const maria_reply& r) {
        unsigned char seq = 1;
        co_await send_maria_packet(socket, "\xfb" + r.local_infile_, seq++);
        std::string content;
        for (;;) {
            auto [pkt_seq, payload] = co_await read_maria_packet(socket);
            if (pkt_seq != seq) {
                maria_commands_.push_back("desync");
                socket.close();
                co_return true;
            }
            ++seq;
            if (payload.empty()) {
                break;
            }
            content += payload;
        }
        maria_commands_.push_back("infile:" + content);
        co_await send_maria_packet(socket, maria_ok(r.affected_rows_, 0, r.status_), seq);
        co_return false;
    }

    asio::awaitable<bool> maria_script(asio::ip::tcp::socket& socket) {
        while (next_maria_ < maria_replies_.size()) {
            const auto& r = maria_replies_[next_maria_];
            while (hold_active(r.read_hold_) && !closing_) {
                co_await wait_gate();
            }
            if (closing_) {
                co_return false;
            }
            std::vector<char> answered;
            while (answered.size() < (std::max<std::size_t>)(r.batch_, 1)) {
                const auto req = co_await maria_command(socket);
                if (!req) {
                    co_return false;
                }
                if (req->type_ == '\x19') {
                    continue;
                }
                if (req->type_ == '\x1a') {
                    co_await send_maria_packet(socket, maria_ok(0, 0, 2), 1);
                    continue;
                }
                const auto taken = next_maria_ + answered.size();
                const auto* next = taken < maria_replies_.size() ? &maria_replies_[taken] : nullptr;
                if (req->type_ == '\x16' && (next == nullptr || !next->prepare_fails_)) {
                    std::string prep;
                    maria_prepared(prep, req->text_, next);
                    co_await asio::async_write(socket, asio::buffer(prep), asio::use_awaitable);
                    continue;
                }
                answered.push_back(req->type_);
            }
            while (held(r) && !closing_) {
                co_await wait_gate();
            }
            if (closing_) {
                co_return false;
            }
            if (r.drop_) {
                ++next_maria_;
                socket.close();
                co_return true;
            }
            if (!r.local_infile_.empty()) {
                ++next_maria_;
                if (co_await maria_local_infile(socket, r)) {
                    co_return true;
                }
                continue;
            }
            std::string resp;
            std::vector<std::pair<std::size_t, std::size_t>> holds;
            for (const char type : answered) {
                if (next_maria_ == maria_replies_.size()) {
                    break;
                }
                maria_response(resp, maria_replies_[next_maria_++], type == '\x17', holds);
            }
            std::size_t sent = 0;
            for (const auto& [offset, hold] : holds) {
                if (offset != sent) {
                    co_await asio::async_write(socket, asio::buffer(resp.data() + sent, offset - sent), asio::use_awaitable);
                    sent = offset;
                }
                while (hold_active(hold) && !closing_) {
                    co_await wait_gate();
                }
                if (closing_) {
                    co_return false;
                }
            }
            co_await asio::async_write(socket, asio::buffer(resp.data() + sent, resp.size() - sent), asio::use_awaitable);
            if (r.close_after_) {
                close_idle_connection(socket);
                co_return true;
            }
        }
        co_return false;
    }

    // --- Session & connection driver ---
    asio::awaitable<void> serve(protocol selected) {
        for (auto& socket : sockets_) {
            sessions_.push_back(asio::co_spawn(io_, serve_session(selected, socket), asio::use_future));
        }
        co_return;
    }

    asio::awaitable<void> serve_session(protocol selected, asio::ip::tcp::socket& socket) {
        for (;;) {
            try {
                co_await serve_connection(selected, socket);
            } catch (const std::system_error& e) {
                const auto c = e.code();
                if (c != asio::error::eof && c != asio::error::connection_reset && c != asio::error::connection_aborted && c != asio::error::broken_pipe && !(closing_ && (c == asio::error::operation_aborted || c == asio::error::bad_descriptor))) {
                    throw;
                }
            }
            const bool done = selected == protocol::mariadb ? next_maria_ >= maria_replies_.size() : next_reply_ >= postgres_replies_.size();
            if (closing_ || after_startup_ != after_startup::reaccept || done) {
                co_return;
            }
            socket = asio::ip::tcp::socket(io_);
        }
    }

    asio::awaitable<void> serve_connection(protocol selected, asio::ip::tcp::socket& socket) {
        co_await acceptor_.async_accept(socket, asio::use_awaitable);
        const auto conn = accepted_++;
        std::map<std::string, std::size_t> stmts;
        if (selected == protocol::postgresql) {
            co_await postgres_startup(socket);
        } else if (selected == protocol::mariadb) {
            co_await maria_startup(socket);
        }
        if (closing_ || !socket.is_open()) {
            co_return;
        }
        if (after_startup_ == after_startup::drop_mid_result) {
            if (selected == protocol::postgresql) {
                if (const auto msgs = co_await postgres_flight(socket, nullptr, stmts)) {
                    std::string resp;
                    pg_flight_response(resp, *msgs, {.rows_ = {"x"}}, false);
                    co_await asio::async_write(socket, asio::buffer(resp), asio::use_awaitable);
                }
            } else if (selected == protocol::mariadb) {
                const auto [seq, cmd] = co_await read_maria_packet(socket, 65536);
                (void)cmd;
                unsigned char out_seq = static_cast<unsigned char>(seq + 1);
                std::string resp;
                maria_pkt(resp, std::string_view("\x01", 1), out_seq++);
                maria_col_def(resp, {.name_ = "v"}, out_seq);
                maria_pkt(resp, std::string_view("\xfe\0\0\x02\0", 5), out_seq++);
                maria_pkt(resp, std::string_view("\x01x", 2), out_seq++);
                co_await asio::async_write(socket, asio::buffer(resp), asio::use_awaitable);
            }
            socket.close();
            co_return;
        }
        if (selected == protocol::postgresql) {
            const bool own = conn < connection_replies_.size();
            auto& replies = own ? connection_replies_[conn] : postgres_replies_;
            auto& next = own ? connection_next_[conn] : next_reply_;
            if (!replies.empty() && co_await postgres_script(socket, replies, next, stmts)) {
                co_return;
            }
        }
        if (selected == protocol::mariadb && !maria_replies_.empty() && co_await maria_script(socket)) {
            co_return;
        }
        std::array<char, 64> buf{};
        for (;;) {
            co_await socket.async_read_some(asio::buffer(buf), asio::use_awaitable);
        }
    }

    asio::io_context io_;
    asio::steady_timer gate_;
    bool defer_authentication_;
    bool maria_session_tracking_;
    after_startup after_startup_;
    std::vector<postgres_reply> postgres_replies_;
    std::vector<std::vector<postgres_reply>> connection_replies_;
    std::vector<std::size_t> connection_next_;
    std::vector<postgres_parse> postgres_parses_;
    std::vector<maria_reply> maria_replies_;
    std::vector<std::string> maria_queries_;
    std::vector<std::string> maria_commands_;
    std::map<std::uint32_t, maria_statement> maria_statements_;
    std::uint32_t maria_statement_ids_{0};
    std::size_t next_maria_{0};
    std::vector<std::size_t> released_holds_;
    std::size_t accepted_{0};
    std::size_t next_reply_{0};
    std::size_t startup_count_{0};
    std::size_t maria_session_setups_{0};
    bool replies_released_{false};
    bool closing_{false};
    std::promise<void> startup_;
    std::future<void> startup_ready_;
    std::promise<void> idle_close_;
    std::future<void> idle_close_ready_;
    bool idle_closed_{false};
    asio::ip::tcp::acceptor acceptor_;
    std::vector<asio::ip::tcp::socket> sockets_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::vector<std::future<void>> sessions_;
    std::future<void> done_;
    std::thread thread_;

    ~impl() noexcept {
        const int unwinding = std::uncaught_exceptions();
        try {
            asio::post(io_, [this] {
                closing_ = true;
                std::error_code ignored;
                acceptor_.close(ignored);
                for (auto& s : sockets_) {
                    s.close(ignored);
                }
                gate_.cancel();
                work_.reset();
            });
            thread_.join();
            done_.get();
            for (auto& session : sessions_) {
                session.get();
            }
        } catch (const std::exception& e) {
            if (unwinding == 0) {
                ADD_FAILURE() << "backend_startup_peer failed: " << e.what();
            }
        } catch (...) {
            if (unwinding == 0) {
                ADD_FAILURE() << "backend_startup_peer failed with unknown exception";
            }
        }
    }
};

backend_startup_peer::backend_startup_peer(protocol selected, bool defer_authentication, after_startup behavior, std::vector<postgres_reply> replies, std::size_t connections) :
    impl_(std::make_unique<impl>(selected, defer_authentication, behavior, std::move(replies), std::vector<std::vector<postgres_reply>>{}, std::vector<maria_reply>{}, connections)) {}

backend_startup_peer::backend_startup_peer(std::vector<std::vector<postgres_reply>> connection_replies) :
    impl_(std::make_unique<impl>(protocol::postgresql, false, after_startup::idle, std::vector<postgres_reply>{}, std::move(connection_replies), std::vector<maria_reply>{}, 0)) {}

backend_startup_peer::backend_startup_peer(std::vector<maria_reply> replies, after_startup behavior, std::size_t connections, bool session_tracking) :
    impl_(std::make_unique<impl>(protocol::mariadb, false, behavior, std::vector<postgres_reply>{}, std::vector<std::vector<postgres_reply>>{}, std::move(replies), connections, session_tracking)) {}

backend_startup_peer::~backend_startup_peer() noexcept = default;

std::uint16_t backend_startup_peer::port() const {
    return impl_->acceptor_.local_endpoint().port();
}
void backend_startup_peer::wait_for_startup() {
    if (impl_->startup_ready_.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        throw std::runtime_error("backend test peer did not receive startup");
    }
    impl_->startup_ready_.get();
}
void backend_startup_peer::wait_for_idle_close() {
    if (impl_->idle_close_ready_.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        throw std::runtime_error("backend test peer did not close its idle connection");
    }
    impl_->idle_close_ready_.get();
}
void backend_startup_peer::authenticate() {
    asio::post(impl_->io_, [this] {
        impl_->gate_.cancel();
    });
}
void backend_startup_peer::release_replies() {
    asio::post(impl_->io_, [this] {
        impl_->replies_released_ = true;
        impl_->gate_.cancel();
    });
}
void backend_startup_peer::release_hold(std::size_t hold) {
    asio::post(impl_->io_, [this, hold] {
        impl_->released_holds_.push_back(hold);
        impl_->gate_.cancel();
    });
}
std::vector<backend_startup_peer::postgres_parse> backend_startup_peer::postgres_parses() {
    return asio::post(impl_->io_, asio::use_future([this] {
        return impl_->postgres_parses_;
    })).get();
}
std::vector<std::string> backend_startup_peer::maria_queries() {
    return asio::post(impl_->io_, asio::use_future([this] {
        return impl_->maria_queries_;
    })).get();
}
std::vector<std::string> backend_startup_peer::maria_commands() {
    return asio::post(impl_->io_, asio::use_future([this] {
        return impl_->maria_commands_;
    })).get();
}
std::size_t backend_startup_peer::startups() {
    return asio::post(impl_->io_, asio::use_future([this] {
        return impl_->startup_count_;
    })).get();
}
std::size_t backend_startup_peer::maria_session_setups() {
    return asio::post(impl_->io_, asio::use_future([this] {
        return impl_->maria_session_setups_;
    })).get();
}
void backend_startup_peer::wait_for_disconnects() {
    if (impl_->done_.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        throw std::runtime_error("backend test peer did not start its sessions");
    }
    for (const auto& s : impl_->sessions_) {
        if (s.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            throw std::runtime_error("backend test connection was not closed");
        }
    }
}

#ifdef RUVIA_ENABLE_DATABASE
db_config backend_startup_peer::config(db_driver driver) const {
    return {.driver_ = driver, .port_ = port(), .username_ = driver == db_driver::mariadb ? "test" : "", .tls_ = {.mode_ = client_tls_mode::disabled}};
}
#endif

}  // namespace ruvia::test
