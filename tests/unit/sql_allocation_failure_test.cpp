#include "rqe/sql/shell.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <new>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

// While armed, the allocation this many allocations ahead on this thread fails, and other threads allocate normally.
// When exhausting, every allocation after it fails as well, as when memory has truly run out.
thread_local std::size_t countdown = 0;
thread_local bool exhausting = false;
thread_local bool exhausted = false;
thread_local bool failed = false;

// Counts one allocation, failing it when it is the chosen one or memory is exhausted.
// A library call may set errno even when it succeeds, so a successful allocation sets it too, exposing code that reads a stale errno.
void count_allocation() {
    if (exhausted) {
        throw std::bad_alloc{};
    }
    if (countdown > 0 && --countdown == 0) {
        failed = true;
        exhausted = exhausting;
        throw std::bad_alloc{};
    }
    errno = EDOM;
}

}

// Every allocation in this program passes through these, plain and aligned, so a chosen allocation can fail with bad_alloc.
// The aligned forms matter because MemoryBudget allocates rows and operator state with them.
void* operator new(std::size_t bytes) {
    count_allocation();
    if (void* memory = std::malloc(bytes == 0 ? 1 : bytes)) {
        return memory;
    }
    throw std::bad_alloc{};
}

void* operator new(std::size_t bytes, std::align_val_t alignment) {
    count_allocation();
    const auto align = static_cast<std::size_t>(alignment);
    if (void* memory = std::aligned_alloc(align, (std::max<std::size_t>(bytes, 1) + align - 1) / align * align)) {
        return memory;
    }
    throw std::bad_alloc{};
}

void operator delete(void* memory) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::align_val_t) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::size_t, std::align_val_t) noexcept {
    std::free(memory);
}

namespace {

namespace fs = std::filesystem;
using Files = std::map<std::string, std::string>;

// Every directory and file under root with its bytes, hidden ones included, so two states compare exactly.
Files snapshot(const fs::path& root) {
    Files files;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        const std::string name = fs::relative(entry.path(), root).generic_string();
        if (entry.is_directory()) {
            files[name + "/"] = "";
            continue;
        }
        std::ifstream in{entry.path(), std::ios::binary};
        std::ostringstream bytes;
        bytes << in.rdbuf();
        files[name] = bytes.str();
    }
    return files;
}

void restore(const fs::path& root, const Files& files) {
    fs::remove_all(root);
    fs::create_directories(root);
    for (const auto& [name, bytes] : files) {
        if (name.ends_with("/")) {
            fs::create_directories(root / name);
            continue;
        }
        std::ofstream out{root / name, std::ios::binary};
        out << bytes;
    }
}

struct Outcome {
    int code = 1;
    bool hit = false;
    std::string output;
    std::string errors;
};

// Runs a script through the shell as a pipe would feed it, failing the given allocation, or none when it is 0.
// An exception that escapes the shell counts as a reported failure, like its exit code 1.
Outcome run(const fs::path& root, const std::string& script, std::size_t fail_at = 0, bool exhaust = false) {
    rqe::sql::ShellOptions options;
    options.session.data_root = root / "data";
    std::istringstream in{script};
    std::ostringstream out;
    std::ostringstream err;
    Outcome outcome;
    failed = false;
    exhausted = false;
    exhausting = exhaust;
    countdown = fail_at;
    try {
        outcome.code = rqe::sql::run_shell(options, in, out, err);
    } catch (...) {
        outcome.code = 1;
    }
    countdown = 0;
    exhausted = false;
    outcome.hit = failed;
    outcome.output = out.str();
    outcome.errors = err.str();
    return outcome;
}

void check(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

// A script that changes data, one that must always be rejected, or a query whose output must be exact.
enum class Kind { Change, Reject, Query };

// Fails each allocation of a script in turn, alone and then with every later one, until the script runs without reaching it.
// A change must end with its whole effect or none, and a retry after a reported failure must make it exactly once.
// A rejected script must stay rejected with nothing changed, and a query must change nothing and print exactly its rows or fail.
void sweep(const fs::path& root, const Files& before, Kind kind, const std::string& script) {
    restore(root, before);
    const Outcome clean = run(root, script);
    const Files after = snapshot(root);
    if (kind == Kind::Change) {
        check(clean.code == 0 && after != before, "the change failed or changed nothing with no allocation failing: " + clean.errors);
    } else if (kind == Kind::Reject) {
        check(clean.code == 1 && after == before, "the script was not rejected cleanly with no allocation failing");
    } else {
        check(clean.code == 0 && after == before, "the query failed or changed data with no allocation failing: " + clean.errors);
    }
    for (const bool exhaust : {false, true}) {
        std::size_t failures = 0;
        for (std::size_t n = 1;; n++) {
            restore(root, before);
            const Outcome outcome = run(root, script, n, exhaust);
            const Files state = snapshot(root);
            const std::string where = std::string{exhaust ? "with every allocation from " : "with allocation "} + std::to_string(n) +
                                      " failing, ";
            if (!outcome.hit) {
                // Only a query's output is fixed, since a change may print timings that differ from run to run.
                check(outcome.code == clean.code && state == after && (kind != Kind::Query || outcome.output == clean.output),
                      where + "the script did not run as it does with no allocation failing");
                break;
            }
            failures++;
            if (kind == Kind::Reject) {
                check(outcome.code == 1, where + "a script that must be rejected succeeded");
                check(state == before, where + "a rejected script changed the data");
                continue;
            }
            if (kind == Kind::Query) {
                check(state == before, where + "a query changed the data");
                check(outcome.code == 1 || outcome.output == clean.output, where + "a query succeeded with output that differs");
                continue;
            }
            if (outcome.code == 0) {
                check(state == after, where + "the script succeeded without making its whole change");
                continue;
            }
            check(state == before, where + "the script reported a failure after changing the data: " + outcome.errors);
            check(run(root, script).code == 0 && snapshot(root) == after, where + "a retry did not make the change exactly once");
        }
        check(failures > 0, "no allocation was failed");
    }
}

// Long names and row counts of ten or more make every confirmation long enough to allocate under both common standard libraries.
// The second column's name is the longer, so reading its schema line allocates again and a read cut short there is visible.
const std::string setup = "CREATE DATABASE warehouse_database; USE warehouse_database; CREATE TABLE source_rows (n INTEGER);"
                          "INSERT INTO source_rows VALUES (1),(2),(3),(4),(5),(6),(7),(8),(9),(10),(11),(12);"
                          "CREATE TABLE destination_rows (n INTEGER UNIQUE); INSERT INTO destination_rows VALUES (100),(200);"
                          "CREATE TABLE strict_rows (key_with_a_long_name INTEGER NOT NULL, value_with_an_even_longer_name_than_the_key TEXT);"
                          "INSERT INTO strict_rows VALUES (1, 'one');";
const std::string use = "USE warehouse_database;\n";

// Sweeps each script against the same starting data, replacing {root} with the swept folder so exports land inside it.
void sweep_all(std::initializer_list<std::pair<Kind, std::string>> scripts) {
    rqe::test::TemporaryDirectory directory;
    fs::create_directories(directory.path() / "exports");
    check(run(directory.path(), setup).code == 0, "the setup failed");
    const Files before = snapshot(directory.path());
    for (const auto& [kind, text] : scripts) {
        std::string script = text;
        for (std::size_t at; (at = script.find("{root}")) != std::string::npos;) {
            script.replace(at, 6, directory.path().string());
        }
        try {
            sweep(directory.path(), before, kind, script);
        } catch (const std::exception& error) {
            throw std::runtime_error(text + "\n" + error.what());
        }
    }
}

// Import files, kept outside the swept folder so that only the engine's own files are compared.
struct Sources {
    rqe::test::TemporaryDirectory directory;

    std::string file(const std::string& name, const std::string& text) const {
        std::ofstream{directory.path() / name, std::ios::binary} << text;
        return "'" + (directory.path() / name).string() + "'";
    }
};

void test_changes() {
    const Sources sources;
    const std::string rows = sources.file("rows.csv", "k,v\n1,a\n2,b\n");
    sweep_all({
        {Kind::Change, use + "INSERT INTO destination_rows SELECT n FROM source_rows ORDER BY n;"},
        {Kind::Change, use + ".stats on\n.timer on\nINSERT INTO destination_rows SELECT n FROM source_rows ORDER BY n;"},
        {Kind::Change, use + "UPDATE source_rows SET n = n + 100;"},
        {Kind::Change, use + "DELETE FROM source_rows WHERE n > 1;"},
        {Kind::Change, use + "CREATE TABLE added_table_with_a_long_name (a INTEGER, b TEXT);"},
        {Kind::Change, use + "CREATE TABLE imported_table_with_a_long_name FROM " + rows + ";"},
        {Kind::Change, use + "CREATE TABLE imported_table_with_a_long_name (k INTEGER UNIQUE, v TEXT) FROM " + rows + ";"},
        {Kind::Change, use + "DROP TABLE source_rows;"},
        // Naming only the first of two columns, so a schema read cut short after it would write rows of the wrong width.
        {Kind::Change, use + "INSERT INTO strict_rows (key_with_a_long_name) VALUES (5);"},
        {Kind::Change, use + "SELECT n FROM source_rows ORDER BY n DESC INTO '{root}/exports/sorted_rows_with_a_long_name.csv';"},
        // Setting up a results file must create it whole or not at all, so a failure never strands an empty file that blocks a retry.
        {Kind::Change, ".output {root}/exports/streamed_rows_with_a_long_name.csv\n"},
        {Kind::Change, "CREATE DATABASE another_warehouse_database;"},
        {Kind::Change, "DROP DATABASE warehouse_database;"},
    });
}

void test_rejections() {
    const Sources sources;
    const std::string duplicates = sources.file("duplicates.csv", "k,v\n7,a\n7,b\n");
    const std::string mistyped = sources.file("mistyped.csv", "k,v\n1,a\n2,b\nx,c\n");
    sweep_all({
        {Kind::Reject, use + "INSERT INTO destination_rows VALUES (100);"},
        {Kind::Reject, use + "INSERT INTO destination_rows SELECT 5 FROM source_rows;"},
        {Kind::Reject, use + "UPDATE destination_rows SET n = 1;"},
        {Kind::Reject, use + "CREATE TABLE imported_table_with_a_long_name (k INTEGER UNIQUE, v TEXT) FROM " + duplicates + ";"},
        {Kind::Reject, use + "CREATE TABLE imported_table_with_a_long_name (k INTEGER, v TEXT) FROM " + mistyped + ";"},
        {Kind::Reject, use + "INSERT INTO strict_rows VALUES (NULL, 'none');"},
        {Kind::Reject, use + "CREATE TABLE source_rows (a INTEGER);"},
        {Kind::Reject, use + "DROP TABLE missing_table_with_a_long_name;"},
    });
}

void test_queries() {
    sweep_all({
        {Kind::Query, use + ".mode csv\nSELECT n % 3 AS r, COUNT(*) AS c, SUM(n) AS s FROM source_rows GROUP BY n % 3 ORDER BY r;\n"
                            "SELECT a.n FROM source_rows a JOIN source_rows b ON a.n = b.n WHERE a.n > 6 ORDER BY a.n DESC;"},
        {Kind::Query, use + "SELECT n FROM source_rows WHERE n <= 3 ORDER BY n;\nSHOW TABLES;\nDESCRIBE destination_rows;"},
        {Kind::Query, use + "SELECT * FROM strict_rows;\nDESCRIBE strict_rows;"},
    });
}

}

int main() {
    return rqe::test::run_tests({
        {"changes", test_changes},
        {"rejections", test_rejections},
        {"queries", test_queries},
    });
}
