#include "rqe/execution/interrupt.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/sql/catalog.hpp"
#include "common/file_helpers.hpp"
#include "common/sql_shell_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <new>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using rqe::test::require;
using namespace rqe::test::shell;

// A CSV already in the database folder under a new table's name is never replaced, even when it is the import's own source.
void test_existing_data_file_kept() {
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d;").code == 0, "the database was not set up");
    const auto file = directory.path() / "data" / "d" / "people.csv";
    write(file, "id\n1\n1\n");
    std::filesystem::permissions(file, std::filesystem::perms::owner_read);
    const auto imported = run(directory.path(), "USE d;\nCREATE TABLE people (id INTEGER UNIQUE) FROM " + quoted(file) + ";");
    const auto created = run(directory.path(), "USE d;\nCREATE TABLE people (id INTEGER);");
    std::filesystem::permissions(file, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    require_error(imported, "will not replace", "an import over its own source was accepted");
    require_error(created, "will not replace", "a CREATE TABLE over an existing data file was accepted");
    require(file_bytes(file) == "id\n1\n1\n", "a CREATE TABLE changed or removed an existing data file");
    require(!std::filesystem::exists(directory.path() / "data" / "d" / "people.schema"), "a refused CREATE TABLE published a schema");
}

// The copy buffer is charged before the table changes, so a budget one byte short refuses the append and leaves the table as it was.
void test_append_buffer_budget() {
    rqe::test::TemporaryDirectory directory;
    const auto from = directory.path() / "new.csv";
    const auto to = directory.path() / "table.csv";
    write(from, "v\n2\n3\n");
    write(to, "v\n1\n");
    rqe::MemoryBudget short_budget{255};
    rqe::test::require_throws<std::bad_alloc>([&] { rqe::sql::append_rows(from, to, short_budget, 256); },
                                              "an append ran without charging its copy buffer");
    require(file_bytes(to) == "v\n1\n", "an append refused for memory changed the table");
    rqe::MemoryBudget budget{256};
    rqe::sql::append_rows(from, to, budget, 256);
    require(file_bytes(to) == "v\n1\n2\n3\n" && budget.used_bytes() == 0, "an append did not copy its rows or kept its buffer charged");
    // A header longer than the buffer is skipped, and only the rows after it are copied.
    write(from, std::string(32768, 'h') + "\n4\n");
    rqe::sql::append_rows(from, to, budget, 256);
    require(file_bytes(to) == "v\n1\n2\n3\n4\n", "a long header was copied or lost the rows after it");
}

// The names in a folder, sorted.
std::vector<std::string> names(const std::filesystem::path& folder) {
    std::vector<std::string> found;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        found.push_back(entry.path().filename().string());
    }
    std::sort(found.begin(), found.end());
    return found;
}

// Requests an interrupt and runs the change, returning whether it stopped for the interrupt and left it pending.
// The interrupt is cleared afterwards, whatever happened.
template <class Change>
bool stopped_by_interrupt(const Change& change) {
    struct Clear {
        ~Clear() { rqe::clear_interrupt(); }
    } clear;
    rqe::request_interrupt(SIGINT);
    try {
        change();
    } catch (const rqe::Interrupted& interrupted) {
        return interrupted.signal() == SIGINT && rqe::pending_interrupt() == SIGINT;
    }
    return false;
}

// A pending interrupt stops each change just before its first lasting step, so nothing changes and no file is left behind.
// Inferring a file's columns and checking a new table's columns, which can take long, stop for it too.
void test_interrupts_stop_changes_before_they_start() {
    rqe::test::TemporaryDirectory directory;
    const auto root = directory.path() / "data";
    rqe::sql::Catalog catalog{root};
    const rqe::Schema schema{{{"k", rqe::DataType::Int64}}};
    require(stopped_by_interrupt([&] { catalog.create_database("d", false); }) && !catalog.has_database("d"),
            "an interrupted CREATE DATABASE made the database");
    catalog.create_database("d", false);
    const auto rows = directory.path() / "rows.csv";
    write(rows, "k\n1\n");
    require(stopped_by_interrupt([&] { (void)rqe::sql::infer_schema(rows); }), "inferring a file's columns ignored an interrupt");
    require(stopped_by_interrupt([&] { catalog.check_new_table("d", "t", schema); }), "checking a new table's columns ignored an interrupt");
    require(stopped_by_interrupt([&] { (void)catalog.create_table("d", "t", schema, {false}); }) && std::filesystem::is_empty(root / "d"),
            "an interrupted CREATE TABLE made the table or left a file");
    const auto table = catalog.create_table("d", "t", schema, {false});
    require(stopped_by_interrupt([&] { (void)catalog.drop_table("d", "t", false); }) && catalog.has_table("d", "t") && file_bytes(table.data) == "k\n",
            "an interrupted DROP TABLE removed the table");
    const auto staged = directory.path() / "staged.csv";
    write(staged, "k\n42\n");
    rqe::MemoryBudget budget{4096};
    require(stopped_by_interrupt([&] { rqe::sql::append_rows(staged, table.data, budget, 64); }) && file_bytes(table.data) == "k\n" &&
                budget.used_bytes() == 0,
            "an interrupted append changed the table or kept its buffer charged");
    require(stopped_by_interrupt([&] { rqe::sql::replace_rows(staged, table.data); }) && file_bytes(table.data) == "k\n" && file_bytes(staged) == "k\n42\n",
            "an interrupted UPDATE or DELETE replaced the table");
    require(stopped_by_interrupt([&] { (void)catalog.drop_database("d", false); }) && catalog.has_table("d", "t"),
            "an interrupted DROP DATABASE removed the database");
    require(names(root) == std::vector<std::string>{"d"} && names(root / "d") == std::vector<std::string>{"t.csv", "t.schema"},
            "an interrupted change left a file behind");
}

// An interrupt that arrives once CREATE TABLE has published its rows waits for the schema, so the whole table is made and the interrupt stays pending.
void test_interrupts_wait_for_a_started_create() {
    rqe::test::TemporaryDirectory directory;
    rqe::sql::Catalog catalog{directory.path() / "data"};
    catalog.create_database("d", false);
    const auto staged = catalog.scratch_path("d", "t");
    write(staged, "k\n42\n");
    bool created = false;
    try {
        (void)catalog.create_table("d", "t", rqe::Schema{{{"k", rqe::DataType::Int64}}}, {false}, staged, [] { rqe::request_interrupt(SIGINT); });
        created = true;
    } catch (const rqe::Interrupted&) {
    }
    const int pending = rqe::pending_interrupt();
    rqe::clear_interrupt();
    require(created && pending == SIGINT, "an interrupt between CREATE TABLE's two files stopped it or was lost");
    require(catalog.has_table("d", "t") && file_bytes(catalog.table("d", "t").data) == "k\n42\n" && !std::filesystem::exists(staged),
            "a CREATE TABLE interrupted between its files did not make the whole table");
}

// DROP DATABASE removes nested folders too, and the shell never deletes a folder it did not just drop, whatever its name.
void test_dropped_database_cleanup() {
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t (a INTEGER); INSERT INTO t VALUES (1);").code == 0,
            "the database was not set up");
    const auto data = directory.path() / "data";
    std::filesystem::create_directories(data / "d" / "nested" / "deeper");
    write(data / "d" / "nested" / "deeper" / "file.txt", "x");
    // Hidden folders that merely look like an interrupted drop belong to someone else, even one named exactly as the engine names its own.
    std::filesystem::create_directories(data / ".dropped-project-backup");
    write(data / ".dropped-project-backup" / "notes.txt", "keep me\n");
    std::filesystem::create_directories(data / ".rqe-dropped-1234" / "inner");
    write(data / ".rqe-dropped-1234" / "inner" / "t.csv", "a\n1\n");
    require_output(run(directory.path(), "DROP DATABASE d;"), "Database d dropped.\n", "a database holding nested folders was not dropped");
    require_output(run(directory.path(), ".mode csv\nSHOW DATABASES;"), "database\n", "a hidden folder was listed as a database");
    require(names(data) == std::vector<std::string>{".dropped-project-backup", ".rqe-dropped-1234"},
            "DROP DATABASE left something behind or removed a folder it did not drop");
    require(file_bytes(data / ".dropped-project-backup" / "notes.txt") == "keep me\n" &&
                file_bytes(data / ".rqe-dropped-1234" / "inner" / "t.csv") == "a\n1\n",
            "opening the shell or dropping a database changed a folder it did not drop");
}

#if !defined(_WIN32)

// A link at a new table's schema name, even to a directory or to nothing, belongs to someone else and is never replaced.
void test_schema_entry_kept() {
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d;").code == 0, "the database was not set up");
    const auto database = directory.path() / "data" / "d";
    std::filesystem::create_directories(directory.path() / "elsewhere");
    std::filesystem::create_directory_symlink(directory.path() / "elsewhere", database / "linked.schema");
    std::filesystem::create_symlink(directory.path() / "missing", database / "dangling.schema");
    for (const std::string name : {"linked", "dangling"}) {
        const auto link = database / (name + ".schema");
        const auto target = std::filesystem::read_symlink(link);
        require_error(run(directory.path(), "USE d;\nCREATE TABLE " + name + " (a INTEGER);"), "will not replace",
                      "a CREATE TABLE over a link at its schema name was accepted");
        require(std::filesystem::is_symlink(link) && std::filesystem::read_symlink(link) == target,
                "a CREATE TABLE replaced a link at its schema name");
        require(!std::filesystem::exists(std::filesystem::symlink_status(database / (name + ".csv"))), "a refused CREATE TABLE left a data file");
    }
}

// Runs a script while regular files may grow to at most limit bytes, with SIGXFSZ ignored so a write past it fails.
Outcome run_with_file_limit(const std::filesystem::path& root, const std::string& script, rlim_t limit,
                            std::size_t memory = 64 * 1024 * 1024) {
    rlimit saved{};
    require(getrlimit(RLIMIT_FSIZE, &saved) == 0, "cannot read the file size limit");
    rlimit lowered = saved;
    lowered.rlim_cur = limit;
    const auto handler = std::signal(SIGXFSZ, SIG_IGN);
    require(setrlimit(RLIMIT_FSIZE, &lowered) == 0, "cannot lower the file size limit");
    Outcome outcome;
    try {
        outcome = run(root, script, memory);
    } catch (...) {
        (void)setrlimit(RLIMIT_FSIZE, &saved);
        std::signal(SIGXFSZ, handler);
        throw;
    }
    require(setrlimit(RLIMIT_FSIZE, &saved) == 0, "cannot restore the file size limit");
    std::signal(SIGXFSZ, handler);
    return outcome;
}

// A write that fails partway reports the failure and leaves the table, or the catalog, exactly as it was.
void test_failed_writes_change_nothing() {
    rqe::test::TemporaryDirectory directory;
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t (s TEXT);"
                                             "INSERT INTO t VALUES ('" + std::string(620, 'a') + "');");
    require(setup.code == 0, setup.err.c_str());
    const auto table = directory.path() / "data" / "d" / "t.csv";
    const std::string before = file_bytes(table);
    require(before.size() == 623, "the table did not hold the expected bytes");
    require_error(run_with_file_limit(directory.path(), "USE d;\nINSERT INTO t VALUES ('" + std::string(160, 'b') + "');", 655),
                  "cannot append rows", "a partial INSERT was reported as a success");
    require(file_bytes(table) == before, "a failed INSERT left part of its row in the table");
    // A write that stops after several full buffers must also be caught, which a stream check alone can miss.
    require(run(directory.path(), "USE d; CREATE TABLE big (s TEXT); INSERT INTO big VALUES ('" + std::string(65536, 'c') + "');").code == 0,
            "the large table was not set up");
    const auto big = directory.path() / "data" / "d" / "big.csv";
    const std::string big_before = file_bytes(big);
    // A 256 KiB budget gives a 16 KiB copy buffer, so the same INSERT also stops partway through a run of buffers.
    for (const std::size_t memory : {std::size_t{64} * 1024 * 1024, std::size_t{256} * 1024}) {
        require_error(run_with_file_limit(directory.path(), "USE d;\nINSERT INTO big VALUES ('" + std::string(35000, 'd') + "');",
                                          big_before.size() + 16384, memory),
                      "cannot append rows", "a short multi-buffer INSERT was reported as a success");
        require(file_bytes(big) == big_before, "a short multi-buffer INSERT left part of its row in the table");
    }
    const auto database = directory.path() / "data" / "d";
    require_error(run_with_file_limit(directory.path(), "USE d;\nCREATE TABLE candidate (a INTEGER, b INTEGER);", 19),
                  "cannot write", "a partial CREATE TABLE was reported as a success");
    require(!std::filesystem::exists(database / "candidate.csv") && !std::filesystem::exists(database / "candidate.schema"),
            "a failed CREATE TABLE published one of its files");
    // A directory in the way makes one publication fail, and whatever was already published must be taken back at once.
    for (const std::string blocker : {"blocked.csv", "blocked.schema"}) {
        std::filesystem::create_directories(database / blocker / "inside");
        require_error(run(directory.path(), "USE d;\nCREATE TABLE blocked (a INTEGER);"), "cannot publish",
                      "a CREATE TABLE did not reach publication, or its failed publication was reported as a success");
        require(std::filesystem::exists(database / blocker / "inside"), "a failed CREATE TABLE removed a directory it did not make");
        // Only a schema file names a table, so every lookup agrees that the directory is not one.
        require_error(run(directory.path(), "USE d;\nDESCRIBE blocked;"), "unknown table", "a directory was described as a table");
        require(!std::filesystem::is_regular_file(database / "blocked.csv") &&
                    !std::filesystem::is_regular_file(database / "blocked.schema"),
                "a CREATE TABLE whose publication failed left one of its files published");
        for (const auto& entry : std::filesystem::directory_iterator(database)) {
            require(entry.path().extension() != ".tmp", "a failed publication left a scratch file");
        }
        std::filesystem::remove_all(database / blocker);
        require(run(directory.path(), "USE d;\nCREATE TABLE blocked (a INTEGER);\nDROP TABLE blocked;").code == 0,
                "a CREATE TABLE could not be retried after a failed publication");
    }
    require_output(run(directory.path(), "USE d;\n.mode csv\nCREATE TABLE candidate (a INTEGER, b INTEGER);\nSELECT b FROM candidate;"),
                   "Using database d.\nTable candidate created.\nb\n", "a failed CREATE TABLE left a table behind");
    for (const auto& entry : std::filesystem::directory_iterator(directory.path() / "data" / "d")) {
        require(entry.path().extension() != ".tmp", "a failed write left a scratch file");
    }
}

// A file the engine cannot read makes the statement fail before it changes anything.
// Permissions cannot stop the superuser from reading, so this check runs only for other users.
void test_unreadable_files_change_nothing() {
    if (geteuid() == 0) {
        return;
    }
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t (v INTEGER); INSERT INTO t VALUES (7);").code == 0,
            "the table was not set up");
    const auto database = directory.path() / "data" / "d";
    const std::string before = file_bytes(database / "t.csv");
    // New files become write-only, so the INSERT's staging file cannot be read back.
    const mode_t mask = umask(0444);
    const auto staged = run(directory.path(), "USE d;\nINSERT INTO t VALUES (8);");
    const auto created = run(directory.path(), "USE d;\nCREATE TABLE u (a INTEGER);");
    umask(mask);
    require_error(staged, "cannot append rows", "an unreadable staging file was reported as an INSERT");
    require(file_bytes(database / "t.csv") == before, "an unreadable staging file changed the table");
    // A results file that such a mask creates write-only is still written, through the handle that created it.
    const auto streamed = directory.path() / "streamed.csv";
    const mode_t output_mask = umask(0444);
    const auto exported = run(directory.path(), "USE d;\n.mode csv\n.output " + streamed.string() + "\nSELECT v FROM t;\n");
    umask(output_mask);
    require(exported.code == 0 && std::filesystem::exists(streamed), ".output failed on a file it created write-only");
    std::filesystem::permissions(streamed, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    require(file_bytes(streamed) == "v\n7\n", ".output did not write its rows to a file it created write-only");
    require_error(created, "u", "a CREATE TABLE whose schema could not be read back was reported as a success");
    require(!std::filesystem::exists(database / "u.csv") && !std::filesystem::exists(database / "u.schema"),
            "a CREATE TABLE that failed to read back left its files");
    require(run(directory.path(), "USE d;\nCREATE TABLE u (a INTEGER);").code == 0, "a failed CREATE TABLE could not be retried");
    // A dropped database whose files the system refuses to delete is still dropped, and the confirmation names where they remain.
    require(run(directory.path(), "CREATE DATABASE kept; USE kept; CREATE TABLE r (a INTEGER); INSERT INTO r VALUES (5);").code == 0,
            "the second database was not set up");
    const auto data = directory.path() / "data";
    std::filesystem::permissions(data / "kept", std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    const auto dropped = run(directory.path(), "DROP DATABASE kept;");
    std::filesystem::path left;
    for (const auto& entry : std::filesystem::directory_iterator(data)) {
        if (entry.path().filename().string().starts_with(".rqe-dropped-")) {
            left = entry.path();
        }
    }
    if (!left.empty()) {
        std::filesystem::permissions(left, std::filesystem::perms::owner_all);
    }
    require(dropped.code == 0 && dropped.out.starts_with("Database kept dropped, but some of its files could not be removed: ") &&
                !left.empty() && dropped.out.find(left.filename().string()) != std::string::npos,
            ("a drop whose files could not all be removed was not reported where they remain:\n" + dropped.out + dropped.err).c_str());
    require(file_bytes(left / "r.csv") == "a\n5\n", "a file the system would not remove was changed");
    require(run(directory.path(), "USE kept;").code == 1, "a dropped database could still be used");
    // A zero-row INSERT reads neither the table nor its constraints, so even an unreadable UNIQUE table accepts it.
    require(run(directory.path(), "USE d; CREATE TABLE keys (k INTEGER UNIQUE); INSERT INTO keys VALUES (1),(2);").code == 0,
            "the keyed table was not set up");
    const std::string keys_before = file_bytes(database / "keys.csv");
    std::filesystem::permissions(database / "keys.csv", std::filesystem::perms::owner_write);
    const auto empty = run(directory.path(), "USE d;\nINSERT INTO keys SELECT v FROM t WHERE v > 100;");
    std::filesystem::permissions(database / "keys.csv", std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    require_output(empty, "Using database d.\n0 rows inserted.\n", "a zero-row INSERT read an unreadable table");
    require(file_bytes(database / "keys.csv") == keys_before, "a zero-row INSERT changed the table");
    // A table whose last byte cannot be read must not gain a blank record.
    std::filesystem::permissions(database / "t.csv", std::filesystem::perms::owner_write);
    const auto appended = run(directory.path(), "USE d;\nINSERT INTO t VALUES (9);");
    std::filesystem::permissions(database / "t.csv", std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    require_error(appended, "cannot append rows", "an INSERT into an unreadable table was reported as a success");
    require(file_bytes(database / "t.csv") == before, "an INSERT into an unreadable table changed it");
}
#endif

// A schema file holds only the flags the catalog writes, so a damaged one is reported instead of quietly changing constraints.
void test_damaged_schema_files() {
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE p (id INTEGER UNIQUE, name TEXT NOT NULL); INSERT INTO p VALUES (1, 'a');")
                    .code == 0,
            "the table was not set up");
    const auto schema = directory.path() / "data" / "d" / "p.schema";
    const auto damaged = [&](const std::string& text, const char* message) {
        write(schema, text);
        require_error(run(directory.path(), "USE d; DESCRIBE p;"), "has a malformed line", message);
        require_error(run(directory.path(), "USE d; SELECT * FROM p;"), "has a malformed line", message);
    };
    damaged("id\tint64\tnullable\tunique\nname\tstring\tmaybe\t-\n", "a schema with an unknown nullability was accepted");
    damaged("id\tint64\tNULLABLE\tunique\nname\tstring\tnot null\t-\n", "a schema with a nullability in capitals was accepted");
    damaged("id\tint64\tnullable\tuniq\nname\tstring\tnot null\t-\n", "a schema with an unknown uniqueness was accepted");
    damaged("id\tint64\tnullable\tunique\nname\tstring\tnot null\tx\n", "a schema with an unknown uniqueness mark was accepted");
    damaged("id\tint64\tnullable\tunique\t\nname\tstring\tnot null\t-\n", "a schema line with a trailing tab was accepted");
    damaged("id\tint64\tnullable\tunique\t\r\nname\tstring\tnot null\t-\r\n", "a CRLF schema line with a trailing tab was accepted");
    // A schema saved with CRLF line ends keeps both constraints.
    write(schema, "id\tint64\tnullable\tunique\r\nname\tstring\tnot null\t-\r\n");
    require_error(run(directory.path(), "USE d; INSERT INTO p VALUES (1, 'b');"), "UNIQUE constraint failed",
                  "a schema with CRLF line ends lost its UNIQUE column");
    require_error(run(directory.path(), "USE d; INSERT INTO p VALUES (2, NULL);"), "NOT NULL constraint failed",
                  "a schema with CRLF line ends lost its NOT NULL column");
}

}

int main() {
    return rqe::test::run_tests({
#if !defined(_WIN32)
        {"failed writes change nothing", test_failed_writes_change_nothing},
        {"unreadable files change nothing", test_unreadable_files_change_nothing},
#endif
        {"existing data file kept", test_existing_data_file_kept},
        {"dropped database cleanup", test_dropped_database_cleanup},
#if !defined(_WIN32)
        {"schema entry kept", test_schema_entry_kept},
#endif
        {"append buffer budget", test_append_buffer_budget},
        {"damaged schema files", test_damaged_schema_files},
        {"interrupts stop changes before they start", test_interrupts_stop_changes_before_they_start},
        {"interrupts wait for a started CREATE TABLE", test_interrupts_wait_for_a_started_create},
    });
}
