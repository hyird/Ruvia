// PostgreSQL ORM tour: typed CRUD, projections, CTE writes, triggers, optional
// Redis query cache, stored generated columns, transaction isolation/cancellation,
// and 1:N / 1:1 / M:N relation graphs with eager loading and joins.
// Build with RUVIA_ENABLE_POSTGRESQL=ON. Usage: ruvia_example_sql_orm [--migrate] [--run]

#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "backend_config.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_migration.h"
#include "ruvia/db_pg_query.h"
#include "ruvia/db_pg_repository.h"
#include "ruvia/db_pg_schema.h"
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/db_schema.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/middleware.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#endif
#include "ruvia/task_group.h"
#include "ruvia/worker_timer.h"

namespace ruvia::examples::sql_orm_example {
using namespace ruvia;

RUVIA_DB_ENTITY(device, "orm_demo_device", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(name, std::string), RUVIA_DB_COLUMN(revision, std::int64_t, db_column_options{.default_expression_ = fixed_string{"1"}}), RUVIA_DB_COLUMN(labels, std::vector<std::string>, db_column_options{.default_expression_ = fixed_string{"ARRAY[]::text[]"}}));
RUVIA_DB_PROJECTION(device_summary, RUVIA_DB_COLUMN(id, std::int64_t), RUVIA_DB_COLUMN(label, std::string), RUVIA_DB_COLUMN(rank, std::int64_t));
RUVIA_DB_ENTITY(line_item, "orm_column_line_item", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(quantity, std::int64_t), RUVIA_DB_COLUMN(unit_price, std::int64_t), RUVIA_DB_COLUMN(total, std::int64_t, db_column_options{.generated_type_ = db_generated_type::stored}));

struct department;
struct employee;
struct profile;
struct user;
struct course;
struct student;

RUVIA_DB_ENTITY(department, "orm_relations.orm_department", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(name, std::string), RUVIA_DB_ONE_TO_MANY(employees, employee, department));
RUVIA_DB_ENTITY(employee, "orm_relations.orm_employee", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(department_id, std::int64_t), RUVIA_DB_COLUMN(name, std::string), RUVIA_DB_MANY_TO_ONE(department, department, RUVIA_DB_JOIN_COLUMN(department_id, id)));
RUVIA_DB_ENTITY(profile, "orm_relations.orm_profile", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(display_name, std::string), RUVIA_DB_ONE_TO_ONE(user, user, RUVIA_DB_INVERSE(profile)));
RUVIA_DB_ENTITY(user, "orm_relations.orm_user", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(profile_id, std::int64_t), RUVIA_DB_COLUMN(login, std::string), RUVIA_DB_ONE_TO_ONE(profile, profile, RUVIA_DB_JOIN_COLUMN(profile_id, id)));
using student_course_table_type = RUVIA_DB_JOIN_TABLE("orm_relations.orm_student_course", RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(student_id, id)), RUVIA_DB_JOIN_COLUMNS(RUVIA_DB_JOIN_COLUMN(course_id, id)));
RUVIA_DB_ENTITY(course, "orm_relations.orm_course", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(title, std::string), RUVIA_DB_MANY_TO_MANY(students, student, RUVIA_DB_INVERSE(courses)));
RUVIA_DB_ENTITY(student, "orm_relations.orm_student", RUVIA_DB_COLUMN(id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(name, std::string), RUVIA_DB_MANY_TO_MANY(courses, course, student_course_table_type));
RUVIA_DB_ENTITY(student_course, "orm_relations.orm_student_course", RUVIA_DB_COLUMN(student_id, std::int64_t, db_column_options{.primary_key_ = true}), RUVIA_DB_COLUMN(course_id, std::int64_t, db_column_options{.primary_key_ = true}));

void require(bool condition, std::string_view message) {
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

std::vector<db_migration> migrations() {
    pg_schema schema;
    schema.create_table<device>({.if_not_exists_ = true});
    schema.create_index(pg_index_definition{.name_ = "orm_demo_device_labels", .table_ = device::table_name(), .keys_ = {{.column_ = "labels"}}, .if_not_exists_ = true, .method_ = pg_index_method::gin});
    pg_procedure version;
    version.begin_if(db_expr::table_column("new", "name").is_distinct_from(db_expr::table_column("old", "name")));
    version.assign("new.revision", db_expr::table_column("old", "revision") + 1);
    version.end_if();
    version.return_value(db_expr::column("new"));
    schema.create_trigger_function("orm_demo_version", version, {.replace_ = true});
    schema.drop_trigger(device::table_name(), "orm_demo_version", {.if_exists_ = true});
    schema.create_trigger({.name_ = "orm_demo_version", .table_ = device::table_name(), .function_ = "orm_demo_version", .events_ = {pg_trigger_event::update}});
    schema.create_table<line_item>({.generated_columns_ = {{"total", db_expr::column("quantity") * db_expr::column("unit_price")}}});
    schema.create_schema("orm_relations", {.if_not_exists_ = true});
    schema.create_table<department>();
    schema.create_table<profile>();
    schema.create_table<course>();
    schema.create_table<employee>();
    schema.create_table<user>();
    schema.create_table<student>();
    schema.create_relation_tables<student>();
    return schema.compile("orm_demo_001");
}

task<void> demonstrate_crud_and_computed(db_client& db, db_client& concurrent) {
    auto exec = db.executor();
    auto devices = exec.repository<device>();
    device input;
    input.set<"id">(1).set<"name">("Pump station").set<"revision">(1).set<"labels">(std::vector<std::string>{"telemetry", "zone-a"});
    (void)co_await devices.upsert(input, "id", {.skip_update_if_no_values_changed_ = true});

    const std::array order{device::column<"id">().asc()};
    auto [found, total] = co_await devices.find_and_count({.where_ = device::column<"id">().between(1, 100) && device::column<"name">().like("%station%") && pg_column(device::column<"labels">()).array_contains({"telemetry"}), .order_ = order, .limit_ = 20});
    std::cout << "devices=" << found.size() << " total=" << total << '\n';

    auto summary = devices.query_builder("d");
    const std::array<db_order_term, 1> summary_order{{{db_expr::table_column("d", "id")}}};
    summary.select({{"id"}, {"label", db_expr::call("upper", {db_expr::table_column("d", "name")})}, {"rank", db_expr::call("row_number").over({.order_by_ = summary_order})}});
    (void)co_await summary.get_many<device_summary>();

    co_await exec.in_transaction([](db_transaction& tx) -> task<void> {
        auto repo = tx.repository<device>();
        auto cands = repo.query_builder("c");
        cands.where(device::column<"id">() == 1).limit(1).lock({.mode_ = db_row_lock::update, .skip_locked_ = true});
        auto claim = repo.update_builder("t");
        pg_write_query_builder(claim).update_from_cte("cands", "c");
        claim.set(device::column<"name">().set("Claimed")).where(device::column<"id">("t") == device::column<"id">("c")).returning();
        auto out = repo.query_builder("claimed");
        out.with("cands", cands).with("claimed", claim).from_cte("claimed");
        std::cout << "claimed=" << (co_await out.get_many()).size() << '\n';
        co_await tx.rollback();
    });

    auto items = exec.repository<line_item>();
    line_item li;
    li.set<"id">(1).set<"quantity">(5).set<"unit_price">(7).set<"total">(-1);
    (void)co_await items.upsert(li, "id");
    const auto retained = co_await items.find_first({.where_ = line_item::column<"id">() == 1});
    require(retained && retained->get<"total">() == 35, "computed column mismatch");

    co_await exec.in_transaction([other = concurrent.executor()](db_transaction& snap) -> task<void> {
        auto repo = snap.repository<line_item>();
        const auto before = co_await repo.find_first({.where_ = line_item::column<"id">() == 1});
        line_item patch;
        patch.set<"quantity">(6);
        (void)co_await other.repository<line_item>().update(line_item::column<"id">() == 1, patch);
        const auto after = co_await repo.find_first({.where_ = line_item::column<"id">() == 1});
        require(before && after && before->get<"total">() == 35 && after->get<"total">() == 35, "snapshot drifted");
        bool rejected = false;
        try {
            (void)co_await repo.update(line_item::column<"id">() == 1, patch);
        } catch (const db_error& err) {
            rejected = err.code() == backend_error_code::command_failed;
        }
        require(rejected, "read-only tx accepted write");
    }, {.isolation_ = db_transaction_isolation::repeatable_read, .access_mode_ = db_transaction_access_mode::read_only});

    stop_source stop;
    bool cancelled = false;
    task_group pending(db.worker());
    pending.spawn([exec, tok = stop.token(), &cancelled]() -> task<void> {
        cancelled = co_await exec.in_transaction([tok](db_transaction& tx) -> task<bool> {
            bool hit = false;
            try {
                (void)co_await tx.with_options({.timeout_ = std::chrono::seconds(5), .stop_token_ = tok}).query("SELECT pg_sleep(3)");
            } catch (const db_error& err) {
                hit = err.code() == backend_error_code::cancelled;
            }
            co_return hit && !tx.active();
        });
    }());
    (void)co_await sleep_for(db.worker(), std::chrono::milliseconds(50));
    stop.request_stop();
    co_await pending.join();
    require(cancelled, "cancelled tx did not retire lease");
}

task<void> demonstrate_relations(db_client& db) {
    auto exec = db.executor();
    auto depts = exec.repository<department>();
    auto emps = exec.repository<employee>();
    auto stus = exec.repository<student>();

    for (const auto [id, name] : {std::pair{1LL, "North"}, std::pair{2LL, "South"}}) {
        department r;
        r.set<"id">(id).set<"name">(name);
        (void)co_await depts.upsert(r, "id");
    }
    for (const auto [id, dept, name] : {std::tuple{1LL, 1LL, "Alice"}, std::tuple{2LL, 1LL, "Bob"}, std::tuple{3LL, 2LL, "Carol"}}) {
        employee r;
        r.set<"id">(id).set<"department_id">(dept).set<"name">(name);
        (void)co_await emps.upsert(r, "id");
    }
    profile p;
    p.set<"id">(1).set<"display_name">("Demo");
    (void)co_await exec.repository<profile>().upsert(p, "id");
    user u;
    u.set<"id">(1).set<"profile_id">(1).set<"login">("demo");
    (void)co_await exec.repository<user>().upsert(u, "id");
    for (const auto [id, title] : {std::pair{1LL, "Hydraulics"}, std::pair{2LL, "Controls"}}) {
        course c;
        c.set<"id">(id).set<"title">(title);
        (void)co_await exec.repository<course>().upsert(c, "id");
        student s;
        s.set<"id">(id).set<"name">("Learner");
        (void)co_await stus.upsert(s, "id");
    }
    const std::array<borrowed_text, 2> keys{"student_id", "course_id"};
    for (const auto [sid, cid] : {std::pair{1LL, 1LL}, std::pair{1LL, 2LL}, std::pair{2LL, 2LL}}) {
        student_course l;
        l.set<"student_id">(sid).set<"course_id">(cid);
        (void)co_await exec.repository<student_course>().upsert(l, {.conflict_target_ = keys, .do_nothing_ = true});
    }

    const std::array<borrowed_text, 2> emp_rels{"department", "department.employees"};
    const std::array emp_order{employee::column<"id">().asc()};
    auto [rows, total] = co_await emps.find_and_count({.relations_ = emp_rels, .order_ = emp_order, .limit_ = 25});
    auto qb = emps.query_builder("employee");
    qb.left_join_and_select("department", "department").left_join_and_select("department.employees", "colleague").limit(25);
    auto [joined, joined_total] = co_await qb.get_many_and_count();
    const std::array<borrowed_text, 1> course_rels{"courses.students"};
    const std::array stu_order{student::column<"id">().asc()};
    auto [stu_page, stu_count] = co_await stus.find_and_count({.relations_ = course_rels, .order_ = stu_order, .limit_ = 1});
    require(rows.size() >= 2 && total == 3 && joined.size() >= 2 && joined_total == 3 && stu_page.size() == 1 && stu_count == 2 && stu_page[0].get<"courses">().size() == 2, "relation graph mismatch");
    std::cout << "Verified CRUD/CTE, computed columns, transactions, and 1:N/1:1/M:N relations.\n";
}

task<void> run(const db_config& settings, event_loop_attachment& attachment, const example::environment& env) {
    std::exception_ptr failure;
    std::unique_ptr<db_client> db;
    db_client concurrent(attachment.loop(), settings);
#ifdef RUVIA_ENABLE_REDIS
    std::unique_ptr<redis_client> redis;
#endif
    try {
        if (const auto port = env.get<std::uint16_t>("RUVIA_ORM_CACHE_REDIS_PORT")) {
#ifdef RUVIA_ENABLE_REDIS
            redis = std::make_unique<redis_client>(attachment.loop(), example::redis_config(env, "RUVIA_ORM_CACHE_REDIS"));
            co_await redis->connect();
            auto store = redis->executor();
            db = std::make_unique<db_client>(attachment.loop(), settings, store, db_cache_config{.key_prefix_ = "orm-demo"});
#else
            (void)port;
            throw std::invalid_argument("ORM query caching requires Redis support");
#endif
        } else {
            db = std::make_unique<db_client>(attachment.loop(), settings);
        }
        co_await db->connect({.timeout_ = std::chrono::seconds(5)});
        co_await concurrent.connect({.timeout_ = std::chrono::seconds(5)});
        co_await demonstrate_crud_and_computed(*db, concurrent);
        co_await demonstrate_relations(*db);
#ifdef RUVIA_ENABLE_REDIS
        if (redis) {
            auto exec = db->executor();
            const std::array order{device::column<"id">().asc()};
            (void)co_await exec.repository<device>().find_and_count({.order_ = order, .limit_ = 20, .cache_ = db_cache_options{.id_ = "device-page", .duration_ = std::chrono::seconds(30)}});
            const std::array<std::string_view, 1> ids{"device-page"};
            co_await exec.query_result_cache().remove(ids);
        }
#endif
    } catch (...) {
        failure = std::current_exception();
    }
    if (db) {
        co_await db->shutdown();
    }
    co_await concurrent.shutdown();
#ifdef RUVIA_ENABLE_REDIS
    if (redis) {
        co_await redis->shutdown();
    }
#endif
    attachment.request_stop();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace ruvia::examples::sql_orm_example

int main(int argc, char** argv) {
    using namespace ruvia;
    using namespace ruvia::examples::sql_orm_example;
    try {
        bool migrate = false, execute = false;
        for (int i = 1; i < argc; ++i) {
            if (std::string_view(argv[i]) == "--migrate") {
                migrate = true;
            } else if (std::string_view(argv[i]) == "--run") {
                execute = true;
            } else {
                throw std::invalid_argument("usage: ruvia_example_sql_orm [--migrate] [--run]");
            }
        }
        const auto changes = migrations();
        for (const auto& m : changes) {
            std::cout << m.sql() << ";\n";
        }
        if (!migrate && !execute) {
            return 0;
        }
        auto& app = ruvia::app();
        app.load_dotenv();
        const example::environment env(&app.env());
        const auto settings = example::database_config(env, db_driver::postgresql);
        if (migrate) {
            db_migrator::run(settings, changes);
        }
        if (execute) {
            asio::io_context io(asio::config_from_concurrency_hint(ASIO_CONCURRENCY_HINT_UNSAFE_IO));
            event_loop_attachment attachment(io);
            auto root = attachment.loop().submit(run(settings, attachment, env)).take_value();
            attachment.run();
            std::move(root).take_value();
        }
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
