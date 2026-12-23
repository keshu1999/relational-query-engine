#include "rqe/sql/shell.hpp"
#include "rqe/sql/statistics.hpp"
#include "common/file_helpers.hpp"
#include "common/sql_shell_helpers.hpp"
#include "common/stream_helpers.hpp"
#include "common/test_helpers.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace {

using rqe::test::require;
using namespace rqe::test::shell;
using rqe::test::FillingBuffer;
using rqe::test::EndingInput;
using rqe::test::RefusingAfterEnd;

void test_shell_commands() {
    rqe::test::TemporaryDirectory directory;
    std::filesystem::create_directories(directory.path() / "with space");
    write(directory.path() / "with space" / "t.csv", "k,v\n2,b\n1,a\n");
    write(directory.path() / "script.sql", "USE d;\nSELECT COUNT(*) AS n FROM t;\n");
    const auto output = directory.path() / "with space" / "out.csv";
    const auto outcome = run(directory.path(),
                             "CREATE DATABASE d; USE d;\n.import '" + (directory.path() / "with space" / "t.csv").string() + "' t\n"
                             ".mode tsv\nSELECT * FROM t ORDER BY k;\n.join hash\n.witness off\n.memory 65536\n"
                             "SELECT * FROM t ORDER BY k;\n.output '" + output.string() + "'\nSELECT v FROM t ORDER BY k;\n"
                             ".output stdout\n.read " + (directory.path() / "script.sql").string() + "\n.timer on\nSELECT 1;\n"
                             ".quit\nSELECT 2;\n");
    require(outcome.code == 0, "the shell commands failed");
    require(outcome.out.starts_with("Database d created.\nUsing database d.\nTable t created with 2 rows.\n"
                                    "k\tv\n1\ta\n2\tb\nk\tv\n1\ta\n2\tb\nUsing database d.\nn\n2\n1\n1\nTime: "),
            ("the shell commands printed the wrong output:\n" + outcome.out).c_str());
    // With the timer on, a statement run after .quit would print a second time.
    require(outcome.out.find("Time: ") == outcome.out.rfind("Time: "), "a statement after .quit ran");
    std::ifstream saved{output};
    const std::string text{std::istreambuf_iterator<char>{saved}, {}};
    require(text == "v\na\nb\n", "a quoted .output path did not receive the rows");
    require_error(run(directory.path(), ".memory abc\n"), ".memory needs a positive number of bytes, not 'abc'",
                  "a malformed .memory was accepted");
}

void test_clear_screen() {
    rqe::test::TemporaryDirectory directory;
    require_output(run(directory.path(), "CREATE DATABASE d;"), "Database d created.\n", "database setup failed");
    const auto script = directory.path() / "clear.sql";
    write(script, ".clear\nSELECT 42 AS answer;\n");
    for (const bool terminal : {true, false}) {
        rqe::sql::ShellOptions options;
        options.session.data_root = directory.path() / "data";
        options.interactive = true;
        options.can_clear_screen = terminal;
        std::istringstream in{"USE d;\n.mode csv\n.clear\n.read " + quoted(script) + "\n.quit\n"};
        std::ostringstream out, err;
        require(rqe::sql::run_shell(options, in, out, err) == 0 && err.str().empty(), ".clear command failed");
        const std::string clear = "\x1b[2J\x1b[H";
        require(out.str().ends_with("rqe(d)> " + (terminal ? clear : "") + "rqe(d)> answer\n42\nrqe(d)> "),
                ".clear did not preserve the prompt and CSV mode or emitted terminal controls in script output");
    }
}

void test_interactive_command_errors() {
    rqe::test::TemporaryDirectory directory;
    const auto script = directory.path() / "bad.sql";
    write(script, ".memory invalid\nSELECT 'script continued';\n");
    const std::string commands = ".tables\n.mode csv\n.read " + quoted(script) +
                                 "\nSELECT 42 AS answer;\n.quit\n";

    rqe::sql::ShellOptions options;
    options.session.data_root = directory.path() / "data";
    options.interactive = true;
    std::istringstream in{commands};
    std::ostringstream out, err;
    require(rqe::sql::run_shell(options, in, out, err) == 0, "interactive .quit returned an error");
    require(err.str().find("no database selected") != std::string::npos &&
            err.str().find(".memory needs a positive number") != std::string::npos,
            "the shell did not report both command errors");
    require(out.str().find("answer\n42\n") != std::string::npos, "command error ended the interactive session");
    require(out.str().find("script continued") == std::string::npos, ".read continued past a failing command");

    const auto batch = run(directory.path(), commands);
    require_error(batch, "no database selected", "batch input continued past .tables");
    require(batch.out.empty(), "batch input executed commands after the error");
}

// An INSERT records its own measurements before it changes the table, so its sort appears before the constraint check's.
void test_insert_stats_order() {
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE src (n INTEGER); INSERT INTO src VALUES (5),(3),(4);"
                                  "CREATE TABLE dst (n INTEGER UNIQUE); INSERT INTO dst VALUES (9),(8);").code == 0,
            "the tables were not set up");
    const auto outcome = run(directory.path(), "USE d;\n.stats on\nINSERT INTO dst SELECT n FROM src ORDER BY n;");
    require(outcome.code == 0, outcome.err.c_str());
    const auto source = outcome.out.find("  Sort 1       3 rows");
    const auto check = outcome.out.find("  Sort 2       5 rows");
    require(source != std::string::npos && check != std::string::npos,
            ("the INSERT's sort was not measured before its constraint check:\n" + outcome.out).c_str());
}

// A script that cannot be read to its end, such as a directory, fails instead of running as an empty script.
void test_unreadable_scripts() {
    rqe::test::TemporaryDirectory directory;
    rqe::sql::ShellOptions options;
    options.session.data_root = directory.path() / "data";
    options.scripts = {directory.path().string()};
    std::istringstream in;
    std::ostringstream out;
    std::ostringstream err;
    // POSIX opens a directory and fails to read it, while Windows refuses to open it.
    const auto refused = [](const std::string& errors) {
        return errors.find("could not be read") != std::string::npos || errors.find("cannot open") != std::string::npos;
    };
    require(rqe::sql::run_shell(options, in, out, err) == 1 && refused(err.str()), "a directory given as a script ran as an empty script");
    const auto read = run(directory.path(), ".read " + directory.path().string() + "\n");
    require(read.code == 1 && refused(read.err), ".read of a directory ran as an empty script");
}

// Runs a script whose output stream takes only USE's confirmation, through streams that throw on a failed write as a caller may set them to.
// Each statement's own output is then the first write to fail, which every standard library reports by throwing.
int run_through_throwing_streams(const std::filesystem::path& root, const std::string& script) {
    FillingBuffer taken{static_cast<std::streamsize>(std::string{"Using database d.\n"}.size())};
    FillingBuffer refused{0};
    std::ostream out{&taken};
    std::ostream err{&refused};
    out.exceptions(std::ios::badbit | std::ios::failbit);
    err.exceptions(std::ios::badbit | std::ios::failbit);
    rqe::sql::ShellOptions options;
    options.session.data_root = root / "data";
    std::istringstream in{script};
    try {
        return rqe::sql::run_shell(options, in, out, err);
    } catch (...) {
        return -1;
    }
}

// A finished change is never reported as failed because its confirmation, its export notice, or its timing cannot be written.
void test_confirmations_through_throwing_streams() {
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t (a INTEGER);").code == 0, "the table was not set up");
    require(run_through_throwing_streams(directory.path(), "USE d;\nINSERT INTO t VALUES (1);\n") == 0,
            "an INSERT was reported as failed because its confirmation could not be written");
    const auto exported = directory.path() / "exported.csv";
    require(run_through_throwing_streams(directory.path(), "USE d;\nSELECT a FROM t INTO " + quoted(exported) + ";\n") == 0,
            "an export was reported as failed because its notice could not be written");
    require(run_through_throwing_streams(directory.path(), "USE d;\n.timer on\nINSERT INTO t VALUES (2);\n") == 0,
            "an INSERT was reported as failed because its timing could not be written");
    require_output(run(directory.path(), "USE d;\n.mode csv\nSELECT a FROM t ORDER BY a;"), "Using database d.\na\n1\n2\n",
                   "an INSERT did not keep exactly its one row");
    require(file_bytes(exported) == "a\n1\n", "the export was not published");
}

// When only the output stream throws, a finished change still succeeds and its warning reaches the error stream.
// The output takes USE's confirmation, so the INSERT's is the first write to fail, which every standard library reports by throwing.
void test_thrown_confirmation_warns() {
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t (a INTEGER);").code == 0, "the table was not set up");
    FillingBuffer taken{static_cast<std::streamsize>(std::string{"Using database d.\n"}.size())};
    std::ostream out{&taken};
    out.exceptions(std::ios::badbit | std::ios::failbit);
    std::ostringstream err;
    rqe::sql::ShellOptions options;
    options.session.data_root = directory.path() / "data";
    std::istringstream in{"USE d;\nINSERT INTO t VALUES (1);\n"};
    require(rqe::sql::run_shell(options, in, out, err) == 0, "an INSERT was reported as failed because its confirmation threw");
    require(err.str().find("confirmation could not be written") != std::string::npos, "a confirmation that threw gave no warning");
    require_output(run(directory.path(), "USE d;\n.mode csv\nSELECT a FROM t;"), "Using database d.\na\n1\n", "the INSERT did not keep its row");
}

// At a prompt, the shell's last decorative write after its input ends cannot fail statements that already ran.
void test_prompt_end_through_throwing_streams() {
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t (a INTEGER);").code == 0, "the table was not set up");
    bool ended = false;
    EndingInput typed{"USE d;\nINSERT INTO t VALUES (1);\n", ended};
    RefusingAfterEnd refusing{ended};
    std::istream in{&typed};
    std::ostream out{&refusing};
    std::ostream err{&refusing};
    out.exceptions(std::ios::badbit | std::ios::failbit);
    err.exceptions(std::ios::badbit | std::ios::failbit);
    rqe::sql::ShellOptions options;
    options.session.data_root = directory.path() / "data";
    options.interactive = true;
    int code = -1;
    try {
        code = rqe::sql::run_shell(options, in, out, err);
    } catch (...) {
        code = -2;
    }
    require(ended, "the input was not read to its end");
    require(code == 0, "a write after the input ended failed an INSERT that already ran");
    require_output(run(directory.path(), "USE d;\n.mode csv\nSELECT a FROM t;"), "Using database d.\na\n1\n", "the INSERT did not keep exactly one row");
}

// An error whose message cannot be written, through streams that throw, still ends the shell with status 1 instead of an exception.
void test_errors_through_throwing_streams() {
    rqe::test::TemporaryDirectory directory;
    FillingBuffer refused{0};
    std::ostream out{&refused};
    std::ostream err{&refused};
    out.exceptions(std::ios::badbit | std::ios::failbit);
    err.exceptions(std::ios::badbit | std::ios::failbit);
    rqe::sql::ShellOptions options;
    options.session.data_root = directory.path() / "data";
    std::istringstream in{"SELECT * FROM missing;\n"};
    int code = -1;
    try {
        code = rqe::sql::run_shell(options, in, out, err);
    } catch (...) {
        code = -2;
    }
    require(code == 1, "an error that could not be reported escaped the shell as an exception");
}

// A stream that does not throw reports a failed timing only through its state, and the shell still says so.
void test_unwritten_measurements_warn() {
    rqe::test::TemporaryDirectory directory;
    require(run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t (a INTEGER);").code == 0, "the table was not set up");
    FillingBuffer taken{static_cast<std::streamsize>(std::string{"Using database d.\n1 row inserted.\n"}.size())};
    std::ostream out{&taken};
    std::ostringstream err;
    rqe::sql::ShellOptions options;
    options.session.data_root = directory.path() / "data";
    std::istringstream in{"USE d;\n.timer on\nINSERT INTO t VALUES (1);\n"};
    require(rqe::sql::run_shell(options, in, out, err) == 0, "a statement failed because its timing could not be written");
    require(err.str().find("measurements could not be shown") != std::string::npos, "a timing that could not be written gave no warning");
}

void test_output_files() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "t.csv", "id,name\n1,a\n2,b\n");
    const auto into = directory.path() / "into.csv";
    const auto output = directory.path() / "output.csv";
    const auto outcome = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t FROM " + quoted(directory.path() / "t.csv") +
                                                   ";\nSELECT name FROM t ORDER BY id INTO " + quoted(into) + ";\n.output " +
                                                   output.string() + "\nSELECT id FROM t WHERE id = 2;\n.output stdout\n");
    require(outcome.code == 0 && outcome.out.find("2 rows written to") != std::string::npos, "INTO did not report its rows");
    std::ifstream first{into};
    std::ifstream second{output};
    const std::string a{std::istreambuf_iterator<char>{first}, {}};
    const std::string b{std::istreambuf_iterator<char>{second}, {}};
    require(a == "name\na\nb\n" && b == "id\n2\n", "the output files hold the wrong rows");
    require_error(run(directory.path(), "USE d; SELECT * FROM t INTO " + quoted(into) + ";"), "already exists",
                  "INTO replaced an existing file");
    require_error(run(directory.path(), ".output " + output.string() + "\n"), "already exists", ".output accepted an existing file");
    std::ifstream kept{output};
    require(std::string{std::istreambuf_iterator<char>{kept}, {}} == "id\n2\n", ".output truncated an existing file");
    // A destination that cannot be opened leaves the current one in place, which a prompt shows since its errors do not stop it.
    const auto current = directory.path() / "current.csv";
    rqe::sql::ShellOptions prompt;
    prompt.session.data_root = directory.path() / "data";
    prompt.interactive = true;
    std::istringstream typed{"USE d;\n.output " + current.string() + "\n.output " + output.string() + "\nSELECT id FROM t WHERE id = 1;\n"};
    std::ostringstream shown;
    std::ostringstream errors;
    (void)rqe::sql::run_shell(prompt, typed, shown, errors);
    require(file_bytes(current) == "id\n1\n", "a refused .output moved the results away from the current destination");
}

void test_stats() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "t.csv", "k,v\n3,c\n1,a\n2,b\n");
    const auto outcome = run(directory.path(), "CREATE DATABASE d; USE d;\nCREATE TABLE t FROM " + quoted(directory.path() / "t.csv") +
                                                   ";\n.stats on\n.mode csv\nUSE d;\nSELECT v FROM t ORDER BY k;\n.stats off\nSELECT v FROM t ORDER BY k;\n");
    require(outcome.code == 0, "the statements with .stats failed");
    const std::string& out = outcome.out;
    // USE runs no plan, so only the first query prints measurements, and without color when not writing to a terminal.
    require(out.starts_with("Database d created.\nUsing database d.\nTable t created with 3 rows.\nUsing database d.\nv\na\nb\nc\nStats\n  Time  "),
            ("the measurements did not follow the rows:\n" + out).c_str());
    require(out.find("Stats\n") == out.rfind("Stats\n"), ".stats off did not stop the measurements");
    require(out.find("  Rows         3 scanned, 3 returned\n") != std::string::npos, "the row counts were wrong");
    require(out.find("  Sort 1       3 rows, in memory, at least 3 comparisons by log2(N!)\n") != std::string::npos,
            ("the sort line was wrong:\n" + out).c_str());
    require(out.find('\x1b') == std::string::npos, "measurements were colored outside a terminal");
}

void test_stats_format() {
    rqe::sql::StatsReport report;
    report.budget_bytes = 1 << 20;
    report.stats.peak_bytes = 1 << 19;
    report.rows_returned = 5;
    report.milliseconds = 1.5;
    report.stats.execution.rows_scanned = 1234567;
    rqe::SortMetrics sort;
    sort.input_rows = sort.output_rows = 100;
    sort.initial_run_count = 2;
    sort.initial_run_rows = 100;
    sort.initial_run_bytes = 4096;
    sort.final_fan_in = 2;
    report.stats.execution.sort_metrics.push_back(sort);
    rqe::HashJoinMetrics join;
    join.probe_rows = 10;
    join.build_rows = 4;
    join.partitions = 8;
    join.spilled_partitions = 2;
    join.spilled_rows = 6;
    join.partition_passes = join.deepest_pass = 1;
    report.stats.execution.hash_join_metrics.push_back(join);
    const std::string plain = rqe::sql::format_stats(report, false);
    require(plain == "Stats\n"
                     "  Time         1.5 ms\n"
                     "  Rows         1,234,567 scanned, 5 returned\n"
                     "  Comparisons  0 rows, 0 key columns\n"
                     "  I/O          0 B read, 0 B written\n"
                     "  Memory       512.0 KiB peak of a 1.0 MiB budget (50%)\n"
                     "  Sort 1       100 rows, spilled 2 runs averaging 50 rows (4.0 KiB), final fan-in 2, at least 525 comparisons by log2(N!)\n"
                     "  Hash join 1  10 probe and 4 build rows, 8 partitions, 2 spilled with 6 rows, 1 later pass, deepest 1\n",
            ("the plain measurements were laid out wrongly:\n" + plain).c_str());
    const std::string colored = rqe::sql::format_stats(report, true);
    require(colored.find("\x1b[35mTime         \x1b[0m\x1b[35m1.5 ms\x1b[0m") != std::string::npos,
            "the timing label or value lacked its terminal color");
    require(colored.find("\x1b[36mRows         \x1b[0m") != std::string::npos && colored.find("\x1b[33mspilled 2 runs\x1b[0m") != std::string::npos &&
                colored.find("\x1b[32m(50%)\x1b[0m") != std::string::npos,
            "the colored measurements lacked their colors");
}

}

int main() {
    return rqe::test::run_tests({
        {"shell commands", test_shell_commands},
        {"clear screen", test_clear_screen},
        {"interactive command errors", test_interactive_command_errors},
        {"unreadable scripts", test_unreadable_scripts},
        {"confirmations through throwing streams", test_confirmations_through_throwing_streams},
        {"a thrown confirmation warns", test_thrown_confirmation_warns},
        {"prompt end through throwing streams", test_prompt_end_through_throwing_streams},
        {"unwritten measurements warn", test_unwritten_measurements_warn},
        {"errors through throwing streams", test_errors_through_throwing_streams},
        {"INSERT measurements before the change", test_insert_stats_order},
        {"output files", test_output_files},
        {"stats", test_stats},
        {"stats format", test_stats_format},
    });
}
