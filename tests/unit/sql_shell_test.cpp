#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/iterator.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/sql/catalog.hpp"
#include "rqe/sql/expression.hpp"
#include "rqe/sql/operators.hpp"
#include "rqe/sql/parser.hpp"
#include "rqe/sql/session.hpp"
#include "rqe/sql/shell.hpp"
#include "rqe/sql/statistics.hpp"
#include "common/execution_helpers.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <sstream>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using rqe::test::require;

struct Outcome {
    int code = 0;
    std::string out;
    std::string err;
};

// Runs a script through the shell in this process, as `Test.exe sql` would read it from a pipe.
Outcome run(const std::filesystem::path& root, const std::string& script, std::size_t memory = 64 * 1024 * 1024,
            bool hash = false, bool witnessed = true) {
    rqe::sql::ShellOptions options;
    options.session.data_root = root / "data";
    options.session.memory_bytes = memory;
    options.session.hash_joins = hash;
    options.session.witnessed = witnessed;
    std::istringstream in{script};
    std::ostringstream out;
    std::ostringstream err;
    Outcome outcome;
    outcome.code = rqe::sql::run_shell(options, in, out, err);
    outcome.out = out.str();
    outcome.err = err.str();
    return outcome;
}

void write(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out{path, std::ios::binary};
    out << text;
}

std::string quoted(const std::filesystem::path& path) {
    return "'" + path.string() + "'";
}

void require_output(const Outcome& outcome, const std::string& expected, const char* message) {
    if (outcome.code != 0 || outcome.out != expected) {
        throw std::runtime_error(std::string{message} + "\nexpected:\n" + expected + "got:\n" + outcome.out + outcome.err);
    }
}

void require_error(const Outcome& outcome, const std::string& reason, const char* message) {
    if (outcome.code != 1 || outcome.err.find(reason) == std::string::npos) {
        throw std::runtime_error(std::string{message} + "\nexpected an error with: " + reason + "\ngot:\n" + outcome.out +
                                 outcome.err);
    }
}

void test_inference() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "mixed.csv",
          "flag,count,delta,ratio,label,late,code,huge\n"
          "TRUE,7,-3,1.5e2,abc,,\"0042\",99999999999999999999\n"
          "false,8,4,2,x y,9,7,1\n");
    write(directory.path() / "tabs.tsv", "a\tb\n1\thello\n");
    const auto outcome = run(directory.path(), "CREATE DATABASE d; USE d;\n"
                                               "CREATE TABLE mixed FROM " + quoted(directory.path() / "mixed.csv") + ";\n"
                                               "CREATE TABLE tabs FROM " + quoted(directory.path() / "tabs.tsv") + ";\n"
                                               ".mode csv\nDESCRIBE mixed;\nSELECT * FROM tabs;\n");
    require_output(outcome,
                   "Database d created.\nUsing database d.\nTable mixed created with 2 rows.\nTable tabs created with 1 row.\n"
                   "column,type,nullable,unique\nflag,BOOLEAN,true,false\ncount,INTEGER,true,false\ndelta,INTEGER,true,false\n"
                   "ratio,DOUBLE,true,false\nlabel,TEXT,true,false\nlate,INTEGER,true,false\ncode,INTEGER,true,false\n"
                   "huge,DOUBLE,true,false\na,b\n1,hello\n",
                   "schema inference gave the wrong types");
}

void test_strict_loading() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "bad_type.csv", "id,name\n1,a\nx,b\n");
    write(directory.path() / "ragged.csv", "id,name\n1,a\n2\n");
    write(directory.path() / "empty.csv", "id,name\n");
    const std::string setup = "CREATE DATABASE d; USE d;\n";
    require_error(run(directory.path(), setup + "CREATE TABLE t FROM " + quoted(directory.path() / "bad_type.csv") + ";"),
                  "line 3: invalid value 'x' in column id", "a row breaking the inferred type was loaded");
    require_error(run(directory.path(), "USE d; CREATE TABLE t FROM " + quoted(directory.path() / "ragged.csv") + ";"),
                  "expected 2 fields, found 1", "a row with too few fields was loaded");
    require_error(run(directory.path(), "USE d; CREATE TABLE t FROM " + quoted(directory.path() / "empty.csv") + ";"),
                  "has no data rows", "a file without data rows was inferred");
    require_output(run(directory.path(), "USE d;\n.mode csv\nSHOW TABLES;\n"), "Using database d.\ntable\n",
                   "a failed load left a table behind");
    require_output(run(directory.path(), "USE d; CREATE TABLE t (id INTEGER, name TEXT) FROM " +
                                             quoted(directory.path() / "empty.csv") + ";\n"),
                   "Using database d.\nTable t created with 0 rows.\n", "an explicit schema did not load a header-only file");
    for (const auto& entry : std::filesystem::directory_iterator(directory.path() / "data" / "d")) {
        require(entry.path().extension() != ".tmp", "a failed load left a scratch file");
    }
}

void test_changes_and_constraints() {
    rqe::test::TemporaryDirectory directory;
    const std::string setup = "CREATE DATABASE d; USE d;\n"
                              "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT NOT NULL, score DOUBLE);\n"
                              "INSERT INTO t VALUES (1, 'a', 1), (2, 'b', NULL);\n"
                              "INSERT INTO t (name, id) VALUES ('c', 3);\n"
                              "UPDATE t SET score = score * 2 + 1 WHERE id < 3;\n"
                              "DELETE FROM t WHERE name = 'b';\n"
                              ".mode csv\nSELECT * FROM t ORDER BY id;\n";
    require_output(run(directory.path(), setup),
                   "Database d created.\nUsing database d.\nTable t created.\n2 rows inserted.\n1 row inserted.\n"
                   "2 rows updated.\n1 row deleted.\nid,name,score\n1,a,3\n3,c,\n",
                   "INSERT, UPDATE and DELETE gave the wrong table");
    const std::string use = "USE d;\n";
    require_error(run(directory.path(), use + "INSERT INTO t VALUES (1, 'dup', 0);"), "UNIQUE constraint failed for column id",
                  "a duplicate key was inserted");
    require_error(run(directory.path(), use + "INSERT INTO t VALUES (4, NULL, 0);"), "NOT NULL constraint failed for column name",
                  "a NULL went into a NOT NULL column");
    require_error(run(directory.path(), use + "INSERT INTO t (id) VALUES (4);"),
                  "NOT NULL constraint failed for column name, which the INSERT leaves out",
                  "an INSERT leaving out a NOT NULL column was not refused for leaving it out");
    require_error(run(directory.path(), use + "INSERT INTO t (id, name, id) VALUES (4, 'd', 5);"), "column 'id' is listed twice",
                  "an INSERT listing a column twice succeeded");
    require_error(run(directory.path(), use + "INSERT INTO t (id, nickname) VALUES (4, 'd');"), "table t has no column 'nickname'",
                  "an INSERT naming an unknown column succeeded");
    require_error(run(directory.path(), use + "INSERT INTO t VALUES ('x', 'y', 0);"), "cannot take a TEXT value",
                  "a string went into an integer column");
    require_error(run(directory.path(), use + "UPDATE t SET id = 3 WHERE id = 1;"), "UNIQUE constraint failed",
                  "an UPDATE made a duplicate key");
    require_error(run(directory.path(), use + "UPDATE t SET name = NULL;"), "NOT NULL constraint failed",
                  "an UPDATE stored a NULL in a NOT NULL column");
    require_output(run(directory.path(), use + ".mode csv\nSELECT * FROM t ORDER BY id;\n"), "Using database d.\nid,name,score\n1,a,3\n3,c,\n",
                   "a failed statement changed the table");
}

void test_queries() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "s.csv", "id,name,year,gpa\n1,Ann,junior,3.5\n2,Bo,senior,\n3,Cy,junior,2.5\n4,Di,,3.9\n");
    write(directory.path() / "e.csv", "id,course,grade\n1,764,A\n1,540,D\n3,764,D\n5,999,B\n");
    const std::string setup = "CREATE DATABASE d; USE d;\nCREATE TABLE s FROM " + quoted(directory.path() / "s.csv") +
                              ";\nCREATE TABLE e FROM " + quoted(directory.path() / "e.csv") + ";\n.mode csv\n";
    const std::string queries =
        "SELECT name FROM s WHERE gpa > 3 ORDER BY name;\n"
        "SELECT s.name, e.course FROM s JOIN e ON s.id = e.id ORDER BY 1, 2;\n"
        "SELECT s.name, e.grade FROM s LEFT JOIN e ON s.id = e.id ORDER BY 1, 2;\n"
        "SELECT s.name, e.course FROM s FULL OUTER JOIN e ON s.id = e.id ORDER BY 1, 2;\n"
        "SELECT year, COUNT(*), AVG(gpa) FROM s GROUP BY year HAVING COUNT(*) >= 1 ORDER BY year;\n"
        "SELECT COUNT(*), COUNT(gpa), SUM(gpa), MIN(name), MAX(gpa) FROM s;\n"
        "SELECT COUNT(*), SUM(gpa) FROM s WHERE id > 100;\n"
        "SELECT name FROM s WHERE id IN (SELECT id FROM e WHERE grade = 'D') ORDER BY name;\n"
        "SELECT name FROM s WHERE id NOT IN (SELECT id FROM e) ORDER BY name;\n"
        "SELECT name FROM s x WHERE EXISTS (SELECT 1 FROM e WHERE e.id = x.id AND e.course = 764) ORDER BY name;\n"
        "SELECT DISTINCT year FROM s ORDER BY year DESC;\n"
        "SELECT id FROM s UNION SELECT id FROM e ORDER BY 1;\n"
        "SELECT id FROM e UNION ALL SELECT id FROM e WHERE grade = 'B' ORDER BY 1 DESC LIMIT 2 OFFSET 1;\n"
        "SELECT id FROM s INTERSECT SELECT id FROM e ORDER BY 1;\n"
        "SELECT id FROM s EXCEPT SELECT id FROM e ORDER BY 1;\n"
        "SELECT name, CASE WHEN gpa >= 3.5 THEN 'high' WHEN gpa IS NULL THEN 'none' ELSE 'low' END AS band FROM s ORDER BY id;\n"
        "SELECT name FROM s WHERE gpa > (SELECT AVG(gpa) FROM s) ORDER BY name;\n"
        "SELECT name FROM s WHERE gpa >= ALL (SELECT gpa FROM s WHERE gpa IS NOT NULL);\n"
        "SELECT name FROM s WHERE name LIKE '_i' OR gpa BETWEEN 2 AND 3 ORDER BY name;\n"
        "SELECT ROWNUM, name FROM s WHERE ROWNUM <= 2;\n"
        "SELECT year, COUNT(DISTINCT name) FROM s GROUP BY year ORDER BY year;\n"
        "SELECT name FROM s ORDER BY gpa DESC;\n"
        "SELECT s.name FROM s LEFT JOIN e ON s.id = e.id WHERE e.grade IS NULL ORDER BY 1;\n"
        "SELECT name FROM s WHERE gpa NOT IN (SELECT gpa FROM s WHERE id = 2);\n";
    const std::string expected =
        "name\nAnn\nDi\n"
        "name,course\nAnn,540\nAnn,764\nCy,764\n"
        "name,grade\nAnn,A\nAnn,D\nBo,\nCy,D\nDi,\n"
        "name,course\n,999\nAnn,540\nAnn,764\nBo,\nCy,764\nDi,\n"
        "year,COUNT(*),AVG(gpa)\n,1,3.9\njunior,2,3\nsenior,1,\n"
        "COUNT(*),COUNT(gpa),SUM(gpa),MIN(name),MAX(gpa)\n4,3,9.9,Ann,3.9\n"
        "COUNT(*),SUM(gpa)\n0,\n"
        "name\nAnn\nCy\n"
        "name\nBo\nDi\n"
        "name\nAnn\nCy\n"
        "year\nsenior\njunior\n\n"
        "id\n1\n2\n3\n4\n5\n"
        "id\n5\n3\n"
        "id\n1\n3\n"
        "id\n2\n4\n"
        "name,band\nAnn,high\nBo,none\nCy,low\nDi,high\n"
        "name\nAnn\nDi\n"
        "name\nDi\n"
        "name\nCy\nDi\n"
        "ROWNUM,name\n1,Ann\n2,Bo\n"
        "year,COUNT(DISTINCT name)\n,1\njunior,2\nsenior,1\n"
        "name\nDi\nAnn\nCy\nBo\n"
        "name\nBo\nDi\n"
        "name\n";
    const std::string prefix = "Database d created.\nUsing database d.\nTable s created with 4 rows.\nTable e created with 4 rows.\n";
    require_output(run(directory.path(), setup + queries), prefix + expected, "queries gave wrong results");
    // A budget of 64 KiB, merge or hash joins, must not change any result.
    std::filesystem::remove_all(directory.path() / "data");
    require_output(run(directory.path(), setup + queries, 65536, true), prefix + expected,
                   "a small budget with hash joins changed the results");
    // Plans without witnesses use the plain operators, which must give the same rows.
    std::filesystem::remove_all(directory.path() / "data");
    require_output(run(directory.path(), setup + queries, 64 * 1024 * 1024, false, false), prefix + expected,
                   "planning without witnesses changed the results");
}

std::string school(const rqe::test::TemporaryDirectory& directory) {
    write(directory.path() / "s.csv", "id,name,year,gpa\n1,Ann,junior,3.5\n2,Bo,senior,\n3,Cy,junior,2.5\n4,Di,,3.9\n");
    write(directory.path() / "e.csv", "id,course,grade\n1,764,A\n1,540,D\n3,764,D\n5,999,B\n");
    return "CREATE DATABASE d; USE d;\nCREATE TABLE s FROM " + quoted(directory.path() / "s.csv") +
           ";\nCREATE TABLE e FROM " + quoted(directory.path() / "e.csv") + ";\n.mode csv\n";
}

void test_subquery_rules() {
    rqe::test::TemporaryDirectory directory;
    const std::string setup = school(directory);
    const std::string prefix = "Database d created.\nUsing database d.\nTable s created with 4 rows.\nTable e created with 4 rows.\n";
    // An uncorrelated EXISTS keeps every clause, and NOT IN or IN over an empty subquery is TRUE or FALSE even for NULL.
    require_output(run(directory.path(), setup +
                       "SELECT name FROM s WHERE EXISTS (SELECT 1 FROM e LIMIT 0);\n"
                       "SELECT COUNT(*) FROM s WHERE EXISTS (SELECT id FROM e GROUP BY id HAVING COUNT(*) > 1);\n"
                       "SELECT name FROM s WHERE year NOT IN (SELECT grade FROM e WHERE grade = 'Z') ORDER BY name;\n"
                       "SELECT name FROM s WHERE year NOT IN (SELECT grade FROM e WHERE grade = 'Z') OR id = 99 ORDER BY name;\n"
                       "SELECT name FROM s WHERE year IN (SELECT grade FROM e WHERE grade = 'Z') OR id = 99;\n"),
                   prefix + "name\nCOUNT(*)\n4\nname\nAnn\nBo\nCy\nDi\nname\nAnn\nBo\nCy\nDi\nname\n",
                   "EXISTS or an empty IN subquery gave wrong rows");
    const std::string use = "USE d;\n";
    require_error(run(directory.path(), use + "SELECT name FROM s WHERE EXISTS (SELECT 1 FROM e WHERE e.id = s.id "
                                              "GROUP BY e.id HAVING COUNT(*) > 1);"),
                  "a correlated EXISTS cannot use GROUP BY, HAVING", "a correlated EXISTS dropped its HAVING");
    require_error(run(directory.path(), use + "SELECT name FROM s WHERE name IN (SELECT id FROM e) OR id = 1;"),
                  "cannot compare TEXT with INTEGER", "an IN subquery of another type was accepted");
    require_error(run(directory.path(), use + "SELECT name, (SELECT COUNT(*) FROM e WHERE e.id = s.id) FROM s;"),
                  "refers to the outer query", "a correlated scalar subquery was not named as unsupported");
    require_error(run(directory.path(), use + "SELECT name FROM s WHERE id IN (SELECT id FROM e WHERE e.course = s.id);"),
                  "so write it as EXISTS", "a correlated IN was not named as unsupported");
}

void test_loading_and_appending() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "bom.csv", "\xEF\xBB\xBFid,name\n1,a\n");
    require_output(run(directory.path(), "CREATE DATABASE d; USE d;\nCREATE TABLE bom FROM " +
                                             quoted(directory.path() / "bom.csv") + ";\n.mode csv\nSELECT id, name FROM bom;\n"),
                   "Database d created.\nUsing database d.\nTable bom created with 1 row.\nid,name\n1,a\n",
                   "a byte-order mark became part of a column name");
    // A hand edit that drops the table file's final line break must not join the next row onto the last one.
    require_output(run(directory.path(), "USE d; CREATE TABLE h (a INTEGER, b TEXT); INSERT INTO h VALUES (1, 'x');\n"),
                   "Using database d.\nTable h created.\n1 row inserted.\n", "the table was not set up");
    const auto file = directory.path() / "data" / "d" / "h.csv";
    std::ifstream in{file};
    std::string text{std::istreambuf_iterator<char>{in}, {}};
    in.close();
    write(file, text.substr(0, text.size() - 1));
    require_output(run(directory.path(), "USE d; INSERT INTO h VALUES (2, 'y');\n.mode csv\nSELECT * FROM h ORDER BY a;\n"),
                   "Using database d.\n1 row inserted.\na,b\n1,x\n2,y\n", "appending after a hand edit corrupted the table");
}

void test_small_budgets_and_conveniences() {
    rqe::test::TemporaryDirectory directory;
    const std::string setup = school(directory);
    require_output(run(directory.path(), setup +
                       "CREATE TABLE g (year TEXT, n INTEGER);\nINSERT INTO g SELECT year, COUNT(*) FROM s GROUP BY year;\n", 16384),
                   "Database d created.\nUsing database d.\nTable s created with 4 rows.\nTable e created with 4 rows.\n"
                   "Table g created.\n3 rows inserted.\n",
                   "INSERT SELECT failed at a budget where its SELECT works");
    require_error(run(directory.path(), "USE d; SELECT s.name, e.course FROM s JOIN e ON s.id = e.id ORDER BY 1;", 2048),
                  "out of memory under a budget of 2048 bytes, so raise it with .memory", "running out of memory was not explained");
    require_output(run(directory.path(), "USE d;\n.mode csv\n"
                                         "SELECT DISTINCT name FROM s ORDER BY s.name DESC;\n"
                                         "SELECT year AS y, COUNT(*) AS n FROM s GROUP BY y ORDER BY y;\n"
                                         "CREATE TABLE r (gpa DOUBLE); INSERT INTO r VALUES (1.0), (3.5);\n"
                                         "SELECT s.name FROM s JOIN r ON s.id = r.gpa;\n"),
                   "Using database d.\nname\nDi\nCy\nBo\nAnn\ny,n\n,1\njunior,2\nsenior,1\nTable r created.\n2 rows inserted.\nname\nAnn\n",
                   "ORDER BY a qualified column, GROUP BY an alias, or an INTEGER and DOUBLE join failed");
}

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

void test_expressions_and_null_logic() {
    rqe::test::TemporaryDirectory directory;
    require_output(run(directory.path(), ".mode csv\n"
                                         "SELECT NULL AND FALSE, NULL OR TRUE, NOT (NULL = 1) IS NULL, 1 IN (2, NULL), "
                                         "1 IN (1, NULL), NULL AND TRUE, NULL OR FALSE;\n"
                                         "SELECT 7 / 2, 7.0 / 2, 7 % 3, 1 / 0, -(-5), 2 + 3 * 4;\n"
                                         "SELECT 'ab' || 'cd', UPPER('x'), LENGTH('four'), COALESCE(NULL, 'y'), NULLIF(3, 3), ABS(-2);\n"
                                         "SELECT 'abc' LIKE 'a%', 'abc' LIKE 'A%', '50%' LIKE '50!%' ESCAPE '!', 3 NOT BETWEEN 1 AND 2;\n"),
                   "NULL AND FALSE,NULL OR TRUE,NOT (NULL = 1) IS NULL,\"1 IN (2, NULL)\",\"1 IN (1, NULL)\",NULL AND TRUE,NULL OR FALSE\n"
                   "false,true,false,,true,,\n"
                   "7 / 2,7.0 / 2,7 % 3,1 / 0,5,2 + (3 * 4)\n3,3.5,1,,5,14\n"
                   "'ab' || 'cd',UPPER('x'),LENGTH('four'),\"COALESCE(NULL, 'y')\",\"NULLIF(3, 3)\",ABS(-2)\nabcd,X,4,y,,2\n"
                   "'abc' LIKE 'a%','abc' LIKE 'A%','50%' LIKE '50!%' ESCAPE '!',3 NOT BETWEEN 1 AND 2\ntrue,false,true,true\n",
                   "expressions evaluated wrongly");
    require_error(run(directory.path(), "SELECT 9223372036854775807 + 1;"), "integer overflow", "integer overflow was not reported");
}

void test_errors() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "t.csv", "id,name\n1,a\n");
    const std::string setup = "CREATE DATABASE d; USE d; CREATE TABLE t FROM " + quoted(directory.path() / "t.csv") + ";\n";
    require_error(run(directory.path(), "SELECT * FROM t;"), "no database selected", "a query ran without a database");
    require_error(run(directory.path(), setup + "SELECT nope FROM t;"), "line 1, column 8: unknown column 'nope'",
                  "an unknown column was accepted");
    require_error(run(directory.path(), "USE d; SELECT id FROM t a JOIN t b ON a.id = b.id;"), "is ambiguous",
                  "an ambiguous column was accepted");
    require_error(run(directory.path(), "USE d; SELECT name, COUNT(*) FROM t GROUP BY id;"),
                  "must appear in GROUP BY or inside an aggregate", "an ungrouped column was accepted");
    require_error(run(directory.path(), "USE d; SELECT * FROM t WHERE id = 'x';"), "cannot compare INTEGER with TEXT",
                  "a comparison across types was accepted");
    require_error(run(directory.path(), "USE d; SELECT * FROM t a, t b;"), "cross joins are not supported",
                  "a cross join was accepted");
    require_error(run(directory.path(), "USE d; SELECT name FROM t WHERE (id > 1;"), "expected ')'",
                  "a syntax error was accepted");
    require_error(run(directory.path(), "USE d; SELECT * FROM missing;"), "unknown table 'missing'",
                  "an unknown table was accepted");
}

std::string file_bytes(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    std::ostringstream bytes;
    bytes << in.rdbuf();
    return bytes.str();
}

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
    std::vector<std::string> left;
    for (const auto& entry : std::filesystem::directory_iterator(data)) {
        left.push_back(entry.path().filename().string());
    }
    std::sort(left.begin(), left.end());
    require(left == std::vector<std::string>{".dropped-project-backup", ".rqe-dropped-1234"},
            "DROP DATABASE left something behind or removed a folder it did not drop");
    require(file_bytes(data / ".dropped-project-backup" / "notes.txt") == "keep me\n" &&
                file_bytes(data / ".rqe-dropped-1234" / "inner" / "t.csv") == "a\n1\n",
            "opening the shell or dropping a database changed a folder it did not drop");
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
#endif

// A buffer that takes the first bytes it allows and fails every write after them, as a disk that fills does.
struct FillingBuffer : std::streambuf {
    explicit FillingBuffer(std::streamsize allowed) : allowed(allowed) {}

    int_type overflow(int_type c) override {
        if (traits_type::eq_int_type(c, traits_type::eof())) {
            return traits_type::not_eof(c);
        }
        if (allowed == 0) {
            return traits_type::eof();
        }
        allowed--;
        return c;
    }

    std::streamsize xsputn(const char*, std::streamsize size) override {
        const std::streamsize taken = std::min(size, allowed);
        allowed -= taken;
        return taken;
    }

    std::streamsize allowed;
};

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

// Input that marks when it has been read to its end, and output that refuses every write from then on.
// Together they fail only what the shell writes after its input ends.
struct EndingInput : std::streambuf {
    EndingInput(std::string text, bool& ended) : text(std::move(text)), ended(ended) {
        setg(this->text.data(), this->text.data(), this->text.data() + this->text.size());
    }

    int_type underflow() override {
        ended = true;
        return traits_type::eof();
    }

    std::string text;
    bool& ended;
};

struct RefusingAfterEnd : std::streambuf {
    explicit RefusingAfterEnd(const bool& ended) : ended(ended) {}

    int_type overflow(int_type c) override {
        return ended ? traits_type::eof() : traits_type::not_eof(c);
    }

    std::streamsize xsputn(const char*, std::streamsize size) override {
        return ended ? 0 : size;
    }

    const bool& ended;
};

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

// A table name near the file name limit still leaves room for the scratch files its changes use.
void test_long_table_names() {
    rqe::test::TemporaryDirectory directory;
    const std::string name(240, 'n');
    require_output(run(directory.path(), "CREATE DATABASE d; USE d;\n.mode csv\nCREATE TABLE " + name + " (a INTEGER);"
                       "INSERT INTO " + name + " VALUES (1),(2); UPDATE " + name + " SET a = a + 10 WHERE a = 2;"
                       "DELETE FROM " + name + " WHERE a = 1; SELECT a FROM " + name + ";"),
                   "Database d created.\nUsing database d.\nTable " + name + " created.\n2 rows inserted.\n1 row updated.\n"
                   "1 row deleted.\na\n12\n", "a long table name could not be created or changed");
}

// An INSERT that selects no rows succeeds without touching the table, even one whose last line break was removed by hand.
void test_zero_row_insert() {
    rqe::test::TemporaryDirectory directory;
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE a (k INTEGER); CREATE TABLE dst (k INTEGER);"
                                             "INSERT INTO a VALUES (1),(2); INSERT INTO dst VALUES (7);");
    require(setup.code == 0, setup.err.c_str());
    const auto table = directory.path() / "data" / "d" / "dst.csv";
    for (const std::string& stored : {std::string{"k\n7\n"}, std::string{"k\n7"}}) {
        write(table, stored);
        require_output(run(directory.path(), "USE d;\nINSERT INTO dst SELECT k FROM a WHERE k = 100;"),
                       "Using database d.\n0 rows inserted.\n", "an INSERT of no rows failed");
        require(file_bytes(table) == stored, "an INSERT of no rows changed the table");
    }
}

#if !defined(_WIN32)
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

// Empty text, NULL, commas, doubled quotes, and a line break inside quotes must read alike in schema inference and the table scan.
// The first record holds them, since inference stops once every column has a type, and code gets one only from a quoted empty value.
// An export and a second import must then give back the same table.
void test_csv_round_trip() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "tricky.csv",
          "id,word,note,code\r\n"
          "1,\"say \"\"hi\"\", ok\",\"line one\r\nline two\",\r\n"
          "2,\"\",\"a,b\",\r\n"
          "3,,plain,\"\"\r\n"
          "4,x,last,7\n");
    const std::string types = "column,type,nullable,unique\nid,INTEGER,true,false\nword,TEXT,true,false\nnote,TEXT,true,false\n"
                              "code,TEXT,true,false\n";
    require_output(run(directory.path(), "CREATE DATABASE d; USE d;\nCREATE TABLE t FROM " + quoted(directory.path() / "tricky.csv") +
                                             ";\n.mode csv\nDESCRIBE t;\n"),
                   "Database d created.\nUsing database d.\nTable t created with 4 rows.\n" + types,
                   "tricky CSV records did not load with the column types their first values give");
    require_output(run(directory.path(), "USE d;\n.mode csv\n"
                                         "SELECT id, word IS NULL AS no_word, LENGTH(word) AS word_length, LENGTH(note) AS note_length, "
                                         "code IS NULL AS no_code, LENGTH(code) AS code_length FROM t ORDER BY id;\n"
                                         "SELECT id FROM t WHERE (word = 'say \"hi\", ok' AND note LIKE 'line one__line two') OR note = 'a,b' "
                                         "ORDER BY id;\n"),
                   "Using database d.\nid,no_word,word_length,note_length,no_code,code_length\n1,false,12,18,true,\n2,false,0,3,true,\n"
                   "3,true,,5,false,0\n4,false,1,4,false,1\nid\n1\n2\n",
                   "loading the table changed a quoted value or lost the difference between empty text and NULL");
    const auto exported = directory.path() / "out.csv";
    const auto outcome = run(directory.path(), "USE d; SELECT * FROM t ORDER BY id INTO " + quoted(exported) + ";\n");
    require(outcome.code == 0 && file_bytes(exported) == "id,word,note,code\n1,\"say \"\"hi\"\", ok\",\"line one\r\nline two\",\n"
                                                         "2,\"\",\"a,b\",\n3,,plain,\"\"\n4,x,last,7\n",
            "the export did not write tricky values in quoted CSV form");
    require_output(run(directory.path(), "USE d; CREATE TABLE u FROM " + quoted(exported) + ";\n.mode csv\nDESCRIBE u;\n"
                                         "SELECT * FROM t EXCEPT SELECT * FROM u;\nSELECT * FROM u EXCEPT SELECT * FROM t;\n"),
                   "Using database d.\nTable u created with 4 rows.\n" + types + "id,word,note,code\nid,word,note,code\n",
                   "importing the export again gave a different table");
}

}

void test_aggregates_changes_and_exports() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "o.csv", "status,priority\na,1\na,\nb,2\na,1\n");
    // Aggregates over different CASE expressions, and different scalar subqueries, are separate columns.
    require_output(run(directory.path(), "CREATE DATABASE d; USE d;\nCREATE TABLE o FROM " + quoted(directory.path() / "o.csv") +
                                             ";\n.mode csv\nSELECT status, SUM(CASE WHEN priority = 1 THEN 1 ELSE 0 END) AS urgent, "
                                             "SUM(CASE WHEN priority IS NULL THEN 1 ELSE 0 END) AS unranked, (SELECT COUNT(*) FROM o) AS a, "
                                             "(SELECT MAX(priority) FROM o) AS b FROM o GROUP BY status ORDER BY status;\n"),
                   "Database d created.\nUsing database d.\nTable o created with 4 rows.\nstatus,urgent,unranked,a,b\na,2,1,4,2\nb,0,0,4,2\n",
                   "two CASE aggregates or two scalar subqueries were taken for one");
    // UPDATE and DELETE may use subqueries, which see the table as it was before the change.
    require_output(run(directory.path(), "USE d;\nUPDATE o SET priority = (SELECT MAX(priority) FROM o) "
                                         "WHERE status IN (SELECT status FROM o WHERE priority IS NULL);\n"
                                         "DELETE FROM o WHERE status IN (SELECT status FROM o WHERE priority = 2 AND status = 'b');\n"
                                         ".mode csv\nSELECT status, priority FROM o ORDER BY status, priority;\n"),
                   "Using database d.\n3 rows updated.\n1 row deleted.\nstatus,priority\na,2\na,2\na,2\n",
                   "UPDATE or DELETE with a subquery changed the wrong rows");
    // Results saved to a .tsv file are tab-separated, so they load back as the same columns.
    const auto saved = directory.path() / "by.tsv";
    require_output(run(directory.path(), "USE d;\nSELECT status, COUNT(*) AS n FROM o GROUP BY status INTO " + quoted(saved) +
                                             ";\nCREATE TABLE counts FROM " + quoted(saved) + ";\n.mode csv\nSELECT SUM(n) FROM counts;\n"),
                   "Using database d.\n1 row written to " + saved.string() + ".\nTable counts created with 1 row.\nSUM(n)\n3\n",
                   "a .tsv result did not load back as its columns");
    // Dropping what is not there with IF EXISTS says so, and INTO never replaces a file.
    require_output(run(directory.path(), "USE d; DROP TABLE IF EXISTS nope; DROP DATABASE IF EXISTS nope;\n"),
                   "Using database d.\nTable nope does not exist.\nDatabase nope does not exist.\n", "dropping a missing table reported it dropped");
    require_error(run(directory.path(), "USE d; SELECT * FROM o INTO " + quoted(saved) + ";"), "already exists, and results never replace a file",
                  "INTO over an existing file was not refused clearly");
    require_output(run(directory.path(), "USE d;\n.mode csv\nSELECT COUNT(*) AS n, COUNT(DISTINCT status) AS s FROM o;"),
                   "Using database d.\nn,s\n3,1\n", "global DISTINCT lost duplicate rows");
    // A double literal never matches an integer one, so a / 2 is not the grouped a / 2.0.
    require_error(run(directory.path(), "USE d; SELECT priority / 2 FROM o GROUP BY priority / 2.0;"), "must appear in GROUP BY",
                  "an integer expression matched a grouped double expression");
}

void test_mixed_distinct_aggregates() {
    rqe::test::TemporaryDirectory directory;
    const std::string start = "USE d;\n.mode csv\n";
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t (g TEXT, a INTEGER, v INTEGER NOT NULL);"
                                             "INSERT INTO t VALUES ('x',10,1),('x',10,2),('x',20,3),('x',NULL,4),"
                                             "('y',20,5),('yy',20,9),('z',NULL,6),(NULL,20,7),(NULL,20,8);");
    require(setup.code == 0, setup.err.c_str());
    require_output(run(directory.path(), start + "SELECT g,COUNT(DISTINCT a) AS d,COUNT(*) AS n,SUM(a) AS s,SUM(v) AS v,"
                       "SUM(DISTINCT a) AS ds,AVG(DISTINCT a) AS av FROM t GROUP BY g ORDER BY g;"),
                   "Using database d.\ng,d,n,s,v,ds,av\n,1,2,40,15,20,20\nx,2,4,40,10,30,15\ny,1,1,20,5,20,20\nyy,1,1,20,9,20,20\nz,0,1,,6,,\n",
                   "mixed aggregates lost a group, an argument, or a duplicate");
    require_output(run(directory.path(), start + "SELECT g,COUNT(*) AS n FROM t GROUP BY g HAVING COUNT(DISTINCT a+0)>0 "
                       "ORDER BY SUM(DISTINCT a+0) DESC, g;"),
                   "Using database d.\ng,n\nx,4\n,2\ny,1\nyy,1\n", "mixed HAVING or ORDER BY used the wrong argument");
    require_output(run(directory.path(), start + "SELECT COUNT(*) AS n,COUNT(DISTINCT a) AS d,SUM(DISTINCT a) AS s "
                       "FROM t WHERE v<0; SELECT g,COUNT(*),COUNT(DISTINCT a) FROM t WHERE v<0 GROUP BY g;"),
                   "Using database d.\nn,d,s\n0,0,\ng,COUNT(*),COUNT(DISTINCT a)\n", "empty mixed aggregation produced the wrong rows");
    require_error(run(directory.path(), start + "SELECT COUNT(*),COUNT(DISTINCT v),COUNT(DISTINCT a) FROM t;"),
                  "same expression", "distinct arguments on different columns were accepted");
}

// Aggregates are matched by their text, so LIKE patterns that differ only in ESCAPE must stay two aggregates.
void test_like_escape_aggregates() {
    rqe::test::TemporaryDirectory directory;
    const std::string start = "USE d;\n.mode csv\n";
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE w (s TEXT);"
                                             "INSERT INTO w VALUES ('a%'),('a!one'),('a!two');");
    require(setup.code == 0, setup.err.c_str());
    require_output(run(directory.path(), start + "SELECT COUNT(CASE WHEN s LIKE 'a!%' ESCAPE '!' THEN 1 END) AS x,"
                       "COUNT(CASE WHEN s LIKE 'a!%' ESCAPE '#' THEN 1 END) AS y,"
                       "COUNT(CASE WHEN s LIKE 'a!%' THEN 1 END) AS z FROM w;"),
                   "Using database d.\nx,y,z\n1,2,2\n", "LIKE aggregates differing only in ESCAPE shared one result");
    require_output(run(directory.path(), start + "SELECT s LIKE 'a!%' ESCAPE '!' AS e,COUNT(*) AS n FROM w "
                       "GROUP BY s LIKE 'a!%' ESCAPE '!' ORDER BY e;"),
                   "Using database d.\ne,n\nfalse,2\ntrue,1\n", "a GROUP BY on LIKE with ESCAPE lost its escape");
    require_error(run(directory.path(), start + "SELECT s LIKE 'a!%' ESCAPE '!',COUNT(*) FROM w GROUP BY s LIKE 'a!%';"),
                  "GROUP BY", "a LIKE with ESCAPE matched the GROUP BY of the same LIKE without it");
    // A quoted column whose name spells out a pattern and an escape is still one column, not that syntax.
    require(run(directory.path(), "USE d; CREATE TABLE patterns (s TEXT, p TEXT, e TEXT, \"p ESCAPE e\" TEXT);"
                                  "INSERT INTO patterns VALUES ('a%','a!%','!','never');").code == 0, "the patterns table was not set up");
    require_output(run(directory.path(), start + "SELECT COUNT(CASE WHEN s LIKE p ESCAPE e THEN 1 END) AS x,"
                       "COUNT(CASE WHEN s LIKE \"p ESCAPE e\" THEN 1 END) AS y FROM patterns;"),
                   "Using database d.\nx,y\n1,0\n", "a quoted column was matched to a LIKE with ESCAPE");
    require_output(run(directory.path(), start + "SELECT COUNT(CASE WHEN s LIKE \"p ESCAPE e\" THEN 1 END) AS y,"
                       "COUNT(CASE WHEN s LIKE p ESCAPE e THEN 1 END) AS x FROM patterns;"),
                   "Using database d.\ny,x\n0,1\n", "a LIKE with ESCAPE was matched to a quoted column");
    require(run(directory.path(), "USE d; CREATE TABLE g (a INTEGER, \"(a + 1)\" INTEGER); INSERT INTO g VALUES (1, 5);").code == 0,
            "the grouping table was not set up");
    require_error(run(directory.path(), start + "SELECT a + 1 FROM g GROUP BY \"(a + 1)\";"),
                  "GROUP BY", "an expression was matched to a GROUP BY column whose name spells it");
    // NOT (b IS NULL) and (NOT b) IS NULL display alike but are different trees, so they must stay apart.
    require(run(directory.path(), "USE d; CREATE TABLE flags (b BOOLEAN); INSERT INTO flags VALUES (TRUE),(FALSE),(NULL);").code == 0,
            "the flags table was not set up");
    require_output(run(directory.path(), start + "SELECT COUNT(CASE WHEN NOT (b IS NULL) THEN 1 END) AS x,"
                       "COUNT(CASE WHEN (NOT b) IS NULL THEN 1 END) AS y FROM flags;"),
                   "Using database d.\nx,y\n2,1\n", "two expressions that display alike shared one aggregate");
    require_output(run(directory.path(), start + "SELECT COUNT(CASE WHEN (NOT b) IS NULL THEN 1 END) AS y,"
                       "COUNT(CASE WHEN NOT (b IS NULL) THEN 1 END) AS x FROM flags;"),
                   "Using database d.\ny,x\n1,2\n", "two expressions that display alike shared one aggregate in reverse");
    require_error(run(directory.path(), start + "SELECT NOT (b IS NULL), COUNT(*) FROM flags GROUP BY (NOT b) IS NULL;"),
                  "GROUP BY", "an expression was matched to a different GROUP BY key that displays alike");
    // Nested calls with different argument splits, and different kinds of node with the same operands, are different expressions.
    require(run(directory.path(), "USE d; CREATE TABLE nums (a INTEGER, x DOUBLE); INSERT INTO nums VALUES (2, 2.46);").code == 0,
            "the numbers table was not set up");
    require_output(run(directory.path(), start + "SELECT SUM(ROUND(ROUND(x, 1))) AS p, SUM(ROUND(ROUND(x), 1)) AS q FROM nums;"),
                   "Using database d.\np,q\n3,2\n", "nested calls with different argument splits shared one aggregate");
    require_output(run(directory.path(), start + "SELECT COUNT(CASE WHEN a BETWEEN 1 AND 3 THEN 1 END) AS p,"
                       "COUNT(CASE WHEN a IN (1, 3) THEN 1 END) AS q FROM nums;"),
                   "Using database d.\np,q\n1,0\n", "BETWEEN and IN over the same operands shared one aggregate");
}

void test_distinct_argument_mask() {
    using rqe::DataType;
    using rqe::Row;
    using rqe::Value;
    const auto null_group = Value::null(DataType::Int64);
    const auto null_arg = Value::null(DataType::String);
    constexpr std::size_t key_bytes = 4096;
    const Value key{std::string(key_bytes, 'a')};
    const auto row = [](Value group, int subgroup, Value argument, int id) {
        return Row{{group, Value{subgroup}, argument, argument, Value{id}}};
    };
    const std::vector<Row> input{
        row(null_group, 1, key, 0), row(null_group, 1, key, 1), row(null_group, 2, key, 2), row(Value{1}, 2, key, 3),
        row(Value{1}, 2, Value{"z"}, 4), row(Value{1}, 2, Value{"z"}, 5), row(Value{1}, 2, null_arg, 6), row(Value{1}, 2, null_arg, 7)
    };
    auto expected = input;
    expected[1].set_value(2, null_arg);
    expected[5].set_value(2, null_arg);
    const rqe::Schema schema{{{"g", DataType::Int64, true}, {"subgroup", DataType::Int64}, {"arg", DataType::String, true},
                              {"plain", DataType::String, true}, {"id", DataType::Int64}}};
    rqe::sql::DistinctArgumentPlan plan{std::make_unique<rqe::ScanPlan>(schema, input), 2};
    rqe::ExecutionContext context;
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    require(iterator->next(output), "mask produced no first row");
    // Scan charges only its output, so dropping the row isolates the mask's retained key.
    output = Row{};
    require(context.memory().used_bytes() >= key_bytes, "mask did not charge the retained string payload");
    iterator->close();
    require(context.memory().used_bytes() == 0, "closing the mask early kept its key");

    iterator->open();
    for (const auto& wanted : expected) {
        require(iterator->next(output), "mask dropped a row");
        rqe::test::check_row(output, wanted);
    }
    require(!iterator->next(output), "mask added a row");
    output = Row{};
    iterator->close();
    require(context.memory().used_bytes() == 0, "mask retained memory after complete iteration");
}

// Opens and drains an iterator, giving each row as its values' display text joined by commas.
std::vector<std::string> drain(rqe::Iterator& iterator) {
    std::vector<std::string> rows;
    iterator.open();
    rqe::Row row;
    while (iterator.next(row)) {
        std::string text;
        for (std::size_t i = 0; i < row.column_count(); i++) {
            text += (i ? "," : "") + rqe::sql::display_text(row.value(i));
        }
        rows.push_back(text);
    }
    iterator.close();
    return rows;
}

// make_iterator lets an iterator outlive its plan, so each SQL iterator must keep what it reads from the plan.
void test_iterators_outlive_plans() {
    using rqe::DataType;
    using rqe::Row;
    using rqe::Value;
    const rqe::Schema schema{{{"v", DataType::Int64}}};
    const std::vector<Row> input{Row{{Value{4}}}, Row{{Value{5}}}};
    rqe::ExecutionContext context;
    auto expression = rqe::sql::bind_column(0, DataType::Int64, false);
    const std::weak_ptr<const rqe::sql::Bound> watched = expression;
    auto compute = std::make_unique<rqe::sql::ComputePlan>(std::make_unique<rqe::ScanPlan>(schema, input),
                                                           rqe::Schema{{{"w", DataType::Int64}}},
                                                           std::vector<rqe::sql::BoundPtr>{std::move(expression)});
    auto computed = compute->make_iterator(context);
    compute.reset();
    require(!watched.expired(), "a compute iterator did not keep its expressions");
    require(drain(*computed) == std::vector<std::string>{"4", "5"}, "a compute iterator failed after its plan was gone");
    auto aggregate = std::make_unique<rqe::sql::GlobalAggregatePlan>(
        std::make_unique<rqe::ScanPlan>(schema, input),
        std::vector<rqe::Aggregate>{rqe::Aggregate::count_rows("n"), rqe::Aggregate::sum(0, "s")});
    auto aggregated = aggregate->make_iterator(context);
    aggregate.reset();
    require(drain(*aggregated) == std::vector<std::string>{"2,9"}, "an aggregate iterator failed after its plan was gone");
}

void test_distinct_argument_after_nulls() {
    using rqe::DataType;
    using rqe::Row;
    using rqe::Value;
    const auto null_arg = Value::null(DataType::String);
    const Row missing{{Value{1}, null_arg, null_arg}};
    const Row present{{Value{1}, Value{"a"}, Value{"a"}}};
    const Row masked{{Value{1}, null_arg, Value{"a"}}};
    const rqe::Schema schema{{{"g", DataType::Int64}, {"arg", DataType::String, true}, {"plain", DataType::String, true}}};
    const std::vector<Row> input{missing, missing, present, present};
    rqe::sql::DistinctArgumentPlan plan{std::make_unique<rqe::ScanPlan>(schema, input), 1};
    rqe::ExecutionContext context;
    rqe::test::check_rows(rqe::test::execute(plan, context), {missing, missing, present, masked});
}

void test_distinct_argument_allocation_failure() {
    using rqe::DataType;
    using rqe::Row;
    using rqe::Value;
    const rqe::Schema schema{{{"g", DataType::Int64}, {"arg", DataType::String}}};
    const std::vector<Row> input{Row{{Value{1}, Value{std::string(4096, 'x')}}}};
    rqe::sql::DistinctArgumentPlan plan{std::make_unique<rqe::ScanPlan>(schema, input), 1};
    rqe::ExecutionOptions options;
    options.memory_budget_bytes = 6144;
    rqe::ExecutionContext context{options};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    rqe::test::require_throws<std::bad_alloc>([&] { (void)iterator->next(output); }, "mask retained a second 4 KiB key under a 6 KiB budget");
    require(context.stats().rows_scanned == 1, "scan ran out of memory before delivering the row to the mask");
    iterator->close();
    require(context.memory().used_bytes() == 0, "mask retained memory after allocation failure");
}

void test_mixed_distinct_spills() {
    rqe::test::TemporaryDirectory directory;
    std::string inputs = "a\n";
    std::string keys = "a\n";
    for (int i = 0; i < 3072; i++) {
        inputs += std::to_string(i % 512) + "\n";
        if (i < 512) {
            keys += std::to_string(i) + "\n";
        }
    }
    write(directory.path() / "input.csv", inputs);
    write(directory.path() / "keys.csv", keys);
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE t (a INTEGER NOT NULL) FROM " +
                           quoted(directory.path() / "input.csv") + "; CREATE TABLE k (a INTEGER NOT NULL) FROM " +
                           quoted(directory.path() / "keys.csv") + ";");
    require(setup.code == 0, setup.err.c_str());
    const std::string query = "SELECT COUNT(*) AS n, COUNT(DISTINCT t.a) AS d, SUM(t.a) AS s FROM t JOIN k ON t.a=k.a;";
    const auto statements = rqe::sql::parse_statements("USE d; " + query);
    require(statements.size() == 2, "expected USE and one mixed aggregate query");
    for (const bool witnessed : {true, false}) {
        rqe::sql::Session session{{.data_root = directory.path() / "data", .memory_bytes = 65536, .witnessed = witnessed, .hash_joins = true}};
        session.execute(statements[0]);
        const auto result = session.execute(statements[1]);
        require(result.plan != nullptr, "mixed aggregation produced no plan");
        // Fetch up to two rows so an extra global aggregate result is visible.
        const auto rows = session.run_rows(*result.plan, 2);
        require(rows.size() == 1, "mixed global aggregation should return one row");
        rqe::test::check_row(rqe::Row{rows.front()}, rqe::Row{{rqe::Value{3072}, rqe::Value{512}, rqe::Value{784896}}});
        const auto& stats = session.statement_stats().execution;
        // The only sort orders the DISTINCT argument and the only hash join joins t to k.
        require(stats.sort_metrics.size() == 1 && stats.sort_metrics.front().initial_run_count > 0, "mixed aggregate sort did not spill");
        require(stats.hash_join_metrics.size() == 1 && stats.hash_join_metrics.front().spilled_partitions > 0, "mixed aggregate hash join did not spill");
    }
    const auto shell = run(directory.path(), "USE d;\n.mode csv\n.join hash\n.memory 65536\n.stats on\n" + query);
    require(shell.code == 0, shell.err.c_str());
    require(shell.out.starts_with("Using database d.\nn,d,s\n3072,512,784896\nStats\n"), "shell did not print the mixed aggregate row followed by statistics");
    require(shell.out.find("Hash join ") != std::string::npos, "shell did not report the selected hash join");
}

void test_mixed_keys_and_quantified() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "i.csv", "a,b\n5,1\n7,2\n");
    write(directory.path() / "d.csv", "d,e\n5.0,1\n7.0,3\n");
    write(directory.path() / "s.csv", "k\n5\n5\n\n");
    write(directory.path() / "t.csv", "k\n5\n6\n7\n");
    const std::string setup = "CREATE DATABASE x; USE x;\nCREATE TABLE i FROM " + quoted(directory.path() / "i.csv") +
                              ";\nCREATE TABLE d FROM " + quoted(directory.path() / "d.csv") + ";\nCREATE TABLE s FROM " +
                              quoted(directory.path() / "s.csv") + ";\nCREATE TABLE t FROM " + quoted(directory.path() / "t.csv") + ";\n.mode csv\n";
    // An INTEGER key meets a DOUBLE key as DOUBLE, while the INTEGER column keeps its type above the join, even beside another key.
    require_output(run(directory.path(), setup +
                       "SELECT i.a / 2, i.a FROM i JOIN d ON i.a = d.d ORDER BY 2;\n"
                       "SELECT * FROM i JOIN d ON i.b = d.e AND d.d = i.a;\n"
                       ".join hash\nSELECT i.a % 2, d.e FROM i FULL JOIN d ON i.a = d.d AND i.b = d.e ORDER BY 1 NULLS LAST, 2;\n"),
                   "Database x created.\nUsing database x.\nTable i created with 2 rows.\nTable d created with 2 rows.\n"
                   "Table s created with 3 rows.\nTable t created with 3 rows.\ni.a / 2,a\n2,5\n3,7\na,b,d,e\n5,1,5,1\ni.a % 2,e\n1,\n1,1\n,3\n",
                   "an INTEGER and DOUBLE join changed a column's type or paired the wrong rows");
    // Every ANY and ALL form works anywhere, and IN with an expression on its left works joined by AND, with SQL's NULL rules.
    require_output(run(directory.path(), "USE x;\n.mode csv\n"
                                         "SELECT a, a = ALL (SELECT k FROM s), a <> ANY (SELECT k FROM s), a = ANY (SELECT k FROM s), "
                                         "a <> ALL (SELECT k FROM s), a = ALL (SELECT k FROM s WHERE k IS NOT NULL) FROM i ORDER BY a;\n"
                                         "SELECT a, a = ALL (SELECT k FROM t), a <> ANY (SELECT k FROM t), a + 1 = ANY (SELECT k FROM t), "
                                         "a + 1 <> ALL (SELECT k FROM t) FROM i ORDER BY a;\n"
                                         "SELECT a FROM i WHERE a + 0 IN (SELECT k FROM s) AND b > 0;\n"
                                         "SELECT ROUND(-0.25), ROUND(0.5);\n"),
                   "Using database x.\na,a = ALL (SELECT k FROM s),a <> ANY (SELECT k FROM s),a = ANY (SELECT k FROM s),"
                   "a <> ALL (SELECT k FROM s),a = ALL (SELECT k FROM s WHERE k IS NOT NULL)\n5,,,true,false,true\n7,false,true,,,false\n"
                   "a,a = ALL (SELECT k FROM t),a <> ANY (SELECT k FROM t),(a + 1) = ANY (SELECT k FROM t),(a + 1) <> ALL (SELECT k FROM t)\n"
                   "5,false,true,true,false\n7,false,true,false,true\n"
                   "a\n5\nROUND(-0.25),ROUND(0.5)\n0,1\n",
                   "ANY, ALL, or IN with an expression gave a wrong answer");
}

// Two hash joins in one plan, each between witnesses, must leave each other and their witnesses room, which wide rows under a large budget test.
// An inner ON condition applies before later joins, so a later outer join keeps and pads the rows it dropped.
void test_inner_condition_before_outer_join() {
    rqe::test::TemporaryDirectory directory;
    const std::string start = "USE d;\n.mode csv\n";
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE a (k INTEGER, v INTEGER);"
                                             "CREATE TABLE b (k INTEGER, v INTEGER); CREATE TABLE c (k INTEGER);"
                                             "INSERT INTO a VALUES (1,2),(2,7); INSERT INTO b VALUES (1,4),(2,3);"
                                             "INSERT INTO c VALUES (1),(2),(3);");
    require(setup.code == 0, setup.err.c_str());
    for (const bool hash : {false, true}) {
        require_output(run(directory.path(), start + "SELECT c.k AS ck, a.k AS ak FROM a JOIN b ON a.k=b.k AND a.v<b.v "
                           "RIGHT JOIN c ON c.k=a.k ORDER BY c.k;", 64 * 1024 * 1024, hash),
                       "Using database d.\nck,ak\n1,1\n2,\n3,\n", "a later right join lost rows an inner ON condition dropped");
        require_output(run(directory.path(), start + "SELECT c.k AS ck, a.k AS ak FROM a JOIN b ON a.k=b.k AND 1=0 "
                           "RIGHT JOIN c ON c.k=a.k ORDER BY c.k;", 64 * 1024 * 1024, hash),
                       "Using database d.\nck,ak\n1,\n2,\n3,\n", "a constant inner ON condition removed padded rows");
        require_output(run(directory.path(), start + "SELECT a.k AS ak FROM a JOIN b ON a.k=b.k AND a.v<b.v ORDER BY a.k;",
                           64 * 1024 * 1024, hash),
                       "Using database d.\nak\n1\n", "an inner ON condition stopped filtering its own join");
        require_output(run(directory.path(), start + "SELECT c.k AS ck FROM a JOIN b ON a.k=b.k RIGHT JOIN c ON c.k=a.k "
                           "WHERE a.v<b.v ORDER BY c.k;", 64 * 1024 * 1024, hash),
                       "Using database d.\nck\n1\n", "a WHERE condition stopped filtering the padded rows");
        require_output(run(directory.path(), start + "SELECT c.k AS ck, a.k AS ak FROM a, b RIGHT JOIN c ON b.k=c.k "
                           "WHERE a.k=b.k ORDER BY c.k;", 64 * 1024 * 1024, hash),
                       "Using database d.\nck,ak\n1,1\n2,2\n", "a comma join key was not applied to rows a later join padded");
    }
}

// ORDER BY names and positions refer only to selected columns, so a key that is not selected never captures a later item.
// The expected rows are SQLite's for the same queries.
void test_order_by_hidden_keys() {
    rqe::test::TemporaryDirectory directory;
    const std::string start = "USE d;\n.mode csv\n";
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE h (id INTEGER, k INTEGER, o1 INTEGER);"
                                             "INSERT INTO h VALUES (1,0,2),(2,0,1),(3,1,0);");
    require(setup.code == 0, setup.err.c_str());
    require_output(run(directory.path(), start + "SELECT id FROM h ORDER BY k, o1;"), "Using database d.\nid\n2\n1\n3\n",
                   "a real column was sorted by the hidden key of an earlier ORDER BY item");
    require_output(run(directory.path(), start + "SELECT id FROM h ORDER BY k, o1 LIMIT 1;"), "Using database d.\nid\n2\n",
                   "LIMIT took the first row of the wrong order");
    require_error(run(directory.path(), start + "SELECT id FROM h ORDER BY k, 2;"), "ORDER BY position 2 is out of range",
                  "an ORDER BY position named a hidden sort key");
    require_output(run(directory.path(), start + "SELECT DISTINCT h.* FROM h ORDER BY h.id DESC;"),
                   "Using database d.\nid,k,o1\n3,1,0\n2,0,1\n1,0,2\n", "a qualified name did not find a column that h.* selected");
    require_output(run(directory.path(), start + "SELECT id, k FROM h ORDER BY o1;"), "Using database d.\nid,k\n3,1\n2,0\n1,0\n",
                   "a key that is not selected did not sort the rows");
    require_output(run(directory.path(), start + "SELECT id AS x FROM h ORDER BY x DESC;"), "Using database d.\nx\n3\n2\n1\n",
                   "an alias did not name its column");
    require_output(run(directory.path(), start + "SELECT id FROM h ORDER BY o1 + k DESC, id;"), "Using database d.\nid\n1\n2\n3\n",
                   "an expression that is not selected did not sort the rows");
    // A real column whose name matches the internal name of a hidden key is still the real column.
    require(run(directory.path(), "USE d; CREATE TABLE q (id INTEGER, k INTEGER, \"(sort key 1)\" INTEGER);"
                                  "INSERT INTO q VALUES (1,0,2),(2,0,1),(3,1,0);").code == 0, "the quoted table was not set up");
    require_output(run(directory.path(), start + "SELECT id FROM q ORDER BY k, \"(sort key 1)\";"), "Using database d.\nid\n2\n1\n3\n",
                   "a column named like a hidden key was captured by it");
}

// An ORDER BY name means the first column an alias or table.* named, as in SQLite, and otherwise an expression over the input.
// That expression finds a selected column however it is spelled, while expressions that differ in any part stay apart.
void test_order_by_names() {
    rqe::test::TemporaryDirectory directory;
    const std::string start = "USE d;\n.mode csv\n";
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE h (id INTEGER, k INTEGER, o1 INTEGER);"
                                             "INSERT INTO h VALUES (1,0,2),(2,0,1),(3,1,0);"
                                             "CREATE TABLE a (id INTEGER, v INTEGER); INSERT INTO a VALUES (1,10),(2,5);"
                                             "CREATE TABLE b (id INTEGER, w INTEGER); INSERT INTO b VALUES (1,7),(2,3);"
                                             "CREATE TABLE labels (s TEXT); INSERT INTO labels VALUES ('a'),('a/'); CREATE TABLE t (x INTEGER);");
    require(setup.code == 0, setup.err.c_str());
    const auto rows = [&](const std::string& query, const std::string& expected, const char* message) {
        require_output(run(directory.path(), start + query), "Using database d.\n" + expected, message);
    };
    const auto error = [&](const std::string& query, const std::string& reason, const char* message) {
        require_error(run(directory.path(), start + query), reason, message);
    };
    rows("SELECT id, -id AS id FROM h ORDER BY id LIMIT 1;", "id,id\n3,-3\n", "an alias lost to an earlier column's own name");
    rows("SELECT id, -id id FROM h ORDER BY id LIMIT 1;", "id,id\n3,-3\n", "an alias without AS lost to an earlier column's own name");
    rows("SELECT h.*, -id AS id FROM h ORDER BY id LIMIT 1;", "id,k,o1,id\n1,0,2,-1\n", "a column from h.* lost its name to a later alias");
    rows("SELECT -id AS id, h.* FROM h ORDER BY id LIMIT 1;", "id,id,k,o1\n-3,3,1,0\n", "an alias lost to a later column from h.*");
    rows("SELECT * FROM a JOIN b ON a.id = b.id ORDER BY id DESC;", "id,v,id,w\n2,5,2,3\n1,10,1,7\n",
         "a name that * gave twice did not mean its first column");
    error("SELECT a.id, b.id FROM a JOIN b ON a.id = b.id ORDER BY id;", "ambiguous", "a name two tables share was taken from a column's own name");
    error("SELECT DISTINCT a.id, b.id FROM a JOIN b ON a.id = b.id ORDER BY id;", "ambiguous", "DISTINCT hid an ambiguous ORDER BY name");
    rows("SELECT a.id, b.id FROM a JOIN b ON a.id = b.id ORDER BY a.id DESC;", "id,id\n2,2\n1,1\n", "a qualified name did not settle the ambiguity");
    error("SELECT DISTINCT id FROM h ORDER BY zz;", "unknown column 'zz'", "DISTINCT hid a misspelled ORDER BY name");
    error("SELECT DISTINCT k FROM h ORDER BY id;", "ORDER BY must name a selected column", "DISTINCT sorted by a column it does not select");
    rows("SELECT -id AS id FROM h ORDER BY h.id;", "id\n-1\n-2\n-3\n", "a qualified name was taken for an alias");
    rows("SELECT o1 AS x, id AS x FROM h ORDER BY x;", "x,x\n0,3\n1,2\n2,1\n", "a later alias won over the first");
    // Another spelling of a selected column finds it, through grouping too, which DISTINCT needs.
    rows("SELECT DISTINCT h.k FROM h ORDER BY k DESC;", "k\n1\n0\n", "a plain name did not find a column selected with its table");
    rows("SELECT DISTINCT h.k, COUNT(*) AS n FROM h GROUP BY k ORDER BY k DESC;", "k,n\n1,1\n0,2\n",
         "a plain name did not find a grouped column selected with its table");
    rows("SELECT DISTINCT k, COUNT(*) AS n FROM h GROUP BY k ORDER BY h.k DESC;", "k,n\n1,1\n0,2\n",
         "a qualified name did not find a grouped column");
    rows("SELECT DISTINCT k + 1 AS p FROM h ORDER BY K + 1 DESC;", "p\n2\n1\n", "an expression in another case did not find its column");
    rows("SELECT id % 2 AS p FROM h ORDER BY id % 3, id;", "p\n1\n1\n0\n", "expressions with different literals shared a column");
    rows("SELECT o1 - id AS p FROM h ORDER BY o1 + id, id;", "p\n1\n-1\n-3\n", "expressions with different operators shared a column");
    rows("SELECT o1 - id AS p FROM h ORDER BY id - o1;", "p\n1\n-1\n-3\n", "expressions with swapped arguments shared a column");
    rows("SELECT CASE k WHEN 1 THEN 1 ELSE 0 END AS c FROM h ORDER BY CASE WHEN k = 1 THEN 0 ELSE 1 END, id;", "c\n1\n0\n0\n",
         "a simple CASE and a searched CASE shared a column");
    // Literals match bit for bit, and a subquery only by its spelling, since binding replaces it with its current value.
    rows("SELECT s, s || -0.0 AS label FROM labels ORDER BY s || 0.0 LIMIT 1;", "s,label\na/,a/-0\n",
         "an ORDER BY key with 0.0 reused a column with -0.0");
    error("SELECT DISTINCT 0 FROM labels ORDER BY (SELECT COUNT(*) FROM t);", "ORDER BY must name a selected column",
          "DISTINCT accepted a subquery whose value matched a selected constant");
    error("SELECT DISTINCT (SELECT MAX(s) FROM labels) AS m FROM labels ORDER BY 'a/';", "ORDER BY must name a selected column",
          "DISTINCT accepted a constant that matched a selected subquery's value");
    rows("SELECT DISTINCT (SELECT COUNT(*) FROM t) AS c FROM labels ORDER BY (SELECT COUNT(*) FROM t);", "c\n0\n",
         "a repeated subquery did not find its column");
    require(run(directory.path(), "USE d; INSERT INTO t VALUES (5);").code == 0, "the subquery's table did not take a row");
    error("SELECT DISTINCT 0 FROM labels ORDER BY (SELECT COUNT(*) FROM t);", "ORDER BY must name a selected column",
          "DISTINCT accepted a subquery once its table had a row");
    rows("SELECT DISTINCT (SELECT COUNT(*) FROM t) AS c FROM labels ORDER BY (SELECT COUNT(*) FROM t);", "c\n1\n",
         "a repeated subquery lost its column once its table had a row");
}

// A GROUP BY number names a select item by its position, and a grouped query reports a misspelled name or a HAVING alias plainly.
void test_group_by_positions() {
    rqe::test::TemporaryDirectory directory;
    const std::string start = "USE d;\n.mode csv\n";
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE h (id INTEGER, k INTEGER, o1 INTEGER);"
                                             "INSERT INTO h VALUES (1,0,2),(2,0,1),(3,1,0);");
    require(setup.code == 0, setup.err.c_str());
    const auto rows = [&](const std::string& query, const std::string& expected, const char* message) {
        require_output(run(directory.path(), start + query), "Using database d.\n" + expected, message);
    };
    const auto error = [&](const std::string& query, const std::string& reason, const char* message) {
        require_error(run(directory.path(), start + query), reason, message);
    };
    rows("SELECT k, COUNT(*) AS n FROM h GROUP BY 1 ORDER BY 1;", "k,n\n0,2\n1,1\n", "GROUP BY 1 did not group by the first select item");
    rows("SELECT COUNT(*) AS n, k FROM h GROUP BY 2 ORDER BY 2;", "n,k\n2,0\n1,1\n", "GROUP BY 2 did not group by the last select item");
    rows("SELECT k + 1 AS p, COUNT(*) AS n FROM h GROUP BY 1 ORDER BY 1;", "p,n\n1,2\n2,1\n", "a position did not group by its item's expression");
    rows("SELECT 5 AS f, COUNT(*) AS n FROM h GROUP BY 1;", "f,n\n5,3\n", "a position naming a constant did not make one group");
    error("SELECT COUNT(*) FROM h GROUP BY 1;", "GROUP BY position 1 names an aggregate", "a position naming an aggregate was not reported as such");
    error("SELECT k, COUNT(*) FROM h GROUP BY 3;", "GROUP BY position 3 is out of range", "a position past the select list was accepted");
    error("SELECT k, COUNT(*) FROM h GROUP BY 0;", "GROUP BY position 0 is out of range", "position 0 was accepted");
    // Every whole number in GROUP BY or ORDER BY is a position, while SQLite takes one past 32 bits as a constant.
    error("SELECT COUNT(*) FROM h GROUP BY 2147483648;", "GROUP BY position 2147483648 is out of range", "a large GROUP BY number was taken as a constant");
    error("SELECT id FROM h ORDER BY 2147483648;", "ORDER BY position 2147483648 is out of range", "a large ORDER BY number was taken as a constant");
    rows("SELECT COUNT(*) AS n FROM h GROUP BY 1.0;", "n\n3\n", "a double in GROUP BY was taken as a position");
    rows("SELECT COUNT(*) AS n FROM h GROUP BY 'x';", "n\n3\n", "a text constant in GROUP BY did not make one group");
    rows("SELECT k AS g, k + 0 AS g, COUNT(*) AS n FROM h GROUP BY g ORDER BY 1;", "g,g,n\n0,0,2\n1,1,1\n", "GROUP BY took a later alias over the first");
    // A misspelled name is unknown, a select alias in HAVING says to repeat its expression, and an ungrouped column keeps its message.
    error("SELECT zz, COUNT(*) FROM h GROUP BY k;", "unknown column 'zz'", "a misspelled select column was reported as ungrouped");
    error("SELECT k, COUNT(*) FROM h GROUP BY k HAVING zz > 1;", "unknown column 'zz'", "a misspelled HAVING column was reported as ungrouped");
    error("SELECT k, COUNT(*) FROM h GROUP BY k ORDER BY zz + 1;", "unknown column 'zz'", "a misspelled ORDER BY column was reported as ungrouped");
    error("SELECT k, COUNT(*) AS c FROM h GROUP BY k HAVING c > 1;", "HAVING cannot use the select alias 'c'",
          "an aggregate's alias in HAVING got the wrong message");
    error("SELECT k AS g, COUNT(*) FROM h GROUP BY g HAVING g > 0;", "HAVING cannot use the select alias 'g'",
          "a group key's alias in HAVING got the wrong message");
    error("SELECT k AS g, COUNT(*) FROM h GROUP BY 1 HAVING MAX(g) > 0;", "HAVING cannot use the select alias 'g'",
          "an aggregate argument's alias in HAVING got the wrong message");
    error("SELECT k AS g, COUNT(*) FROM h GROUP BY 1 HAVING COUNT(DISTINCT g) > 0;", "HAVING cannot use the select alias 'g'",
          "a DISTINCT argument's alias in HAVING got the wrong message");
    rows("SELECT k AS id, COUNT(*) AS n FROM h GROUP BY k HAVING COUNT(id) > 1;", "id,n\n0,2\n", "an input column in HAVING was taken for a select alias");
    error("SELECT o1, COUNT(*) FROM h GROUP BY k;", "column 'o1' must appear in GROUP BY or inside an aggregate", "an ungrouped column lost its message");
}

// An empty subquery decides ALL, ANY, and NOT IN alone, but their left side is still checked, so a mistake never passes as a match.
void test_empty_subqueries() {
    rqe::test::TemporaryDirectory directory;
    const std::string start = "USE d;\n.mode csv\n";
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE h (id INTEGER, k INTEGER, s TEXT);"
                                             "INSERT INTO h VALUES (1,1,'a'),(2,1,'b'),(3,2,'c'); CREATE TABLE t (v INTEGER);");
    require(setup.code == 0, setup.err.c_str());
    const auto rows = [&](const std::string& query, const std::string& expected, const char* message) {
        require_output(run(directory.path(), start + query), "Using database d.\n" + expected, message);
    };
    const auto error = [&](const std::string& query, const std::string& reason, const char* message) {
        require_error(run(directory.path(), start + query), reason, message);
    };
    rows("SELECT id FROM h WHERE k > ALL (SELECT v FROM t);", "id\n1\n2\n3\n", "ALL over an empty subquery was not true");
    rows("SELECT id FROM h WHERE k > ANY (SELECT v FROM t);", "id\n", "ANY over an empty subquery was not false");
    rows("SELECT id FROM h WHERE k NOT IN (SELECT v FROM t);", "id\n1\n2\n3\n", "NOT IN over an empty subquery was not true");
    error("SELECT k, COUNT(*) FROM h GROUP BY 1 HAVING zz > ALL (SELECT v FROM t);", "unknown column 'zz'",
          "a misspelled name beside an empty ALL subquery was not reported");
    error("SELECT id FROM h WHERE zz > ANY (SELECT v FROM t);", "unknown column 'zz'", "a misspelled name beside an empty ANY subquery was not reported");
    error("SELECT id FROM h WHERE s > ALL (SELECT v FROM t);", "cannot compare TEXT with INTEGER",
          "a mismatched type beside an empty ALL subquery was not reported");
    error("SELECT id FROM h WHERE s NOT IN (SELECT v FROM t);", "join keys s and v have different types",
          "a mismatched type beside an empty NOT IN subquery was not reported");
    error("SELECT id FROM h WHERE s <> ALL (SELECT v FROM t);", "join keys s and v have different types",
          "a mismatched type beside an empty <> ALL subquery was not reported");
    // A join with an empty table checks its key types too.
    error("SELECT h.id FROM h JOIN t ON h.s = t.v;", "join keys s and v have different types", "a join with an empty table did not check its key types");
    // A change with such a mistake fails before touching any row.
    error("DELETE FROM h WHERE zz > ALL (SELECT v FROM t);", "unknown column 'zz'", "a DELETE with a misspelled name beside an empty subquery ran");
    rows("SELECT COUNT(*) AS n FROM h;", "n\n3\n", "a failed DELETE removed rows");
    // An aggregate on the left of ALL, ANY, or IN belongs to the grouped query, whether the subquery is empty or not.
    rows("SELECT k FROM h GROUP BY k HAVING COUNT(*) > ALL (SELECT v FROM t) ORDER BY k;", "k\n1\n2\n",
         "an aggregate beside an empty ALL subquery was rejected");
    rows("SELECT k FROM h GROUP BY k HAVING COUNT(*) > ANY (SELECT v FROM t) ORDER BY k;", "k\n", "an aggregate beside an empty ANY subquery was rejected");
    require(run(directory.path(), "USE d; INSERT INTO t VALUES (1);").code == 0, "the subquery's table did not take a row");
    rows("SELECT k FROM h GROUP BY k HAVING COUNT(*) > ALL (SELECT v FROM t) ORDER BY k;", "k\n1\n", "an aggregate beside an ALL subquery was rejected");
    rows("SELECT k FROM h GROUP BY k HAVING COUNT(*) IN (SELECT v FROM t) ORDER BY k;", "k\n2\n", "an aggregate beside an IN subquery was rejected");
    rows("SELECT k, COUNT(*) > ALL (SELECT v FROM t) AS more FROM h GROUP BY k ORDER BY k;", "k,more\n1,true\n2,false\n",
         "an aggregate beside ALL in the select list was rejected");
}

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

// A group key, an aggregate, or a DISTINCT argument matches however its columns are spelled, while different expressions stay apart.
void test_grouping_matches_by_meaning() {
    rqe::test::TemporaryDirectory directory;
    const std::string start = "USE d;\n.mode csv\n";
    const auto setup = run(directory.path(), "CREATE DATABASE d; USE d; CREATE TABLE h (id INTEGER, k INTEGER, o1 INTEGER, s TEXT);"
                                             "INSERT INTO h VALUES (1,0,2,'ab'),(2,0,1,'a%'),(3,1,0,'xb');");
    require(setup.code == 0, setup.err.c_str());
    const auto rows = [&](const std::string& query, const std::string& expected, const char* message) {
        require_output(run(directory.path(), start + query), "Using database d.\n" + expected, message);
    };
    const auto error = [&](const std::string& query, const std::string& reason, const char* message) {
        require_error(run(directory.path(), start + query), reason, message);
    };
    rows("SELECT k + 1 AS p, COUNT(*) AS n FROM h GROUP BY K + 1 ORDER BY 1;", "p,n\n1,2\n2,1\n",
         "a group key in capitals did not match its select expression");
    rows("SELECT h.k + 1 AS p, COUNT(*) AS n FROM h GROUP BY k + 1 ORDER BY 1;", "p,n\n1,2\n2,1\n",
         "a select expression with its table did not match a plain group key");
    rows("SELECT k + 1 AS p, COUNT(*) AS n FROM h GROUP BY h.k + 1 ORDER BY 1;", "p,n\n1,2\n2,1\n",
         "a plain select expression did not match a group key with its table");
    rows("SELECT k + 1 AS p, COUNT(*) AS n FROM h GROUP BY k + 1 HAVING H.K + 1 > 1;", "p,n\n2,1\n",
         "a HAVING expression in another spelling did not match its group key");
    rows("SELECT a.k + 1 AS p, COUNT(*) AS n FROM h a JOIN h b ON a.id = b.id GROUP BY A.K + 1 ORDER BY 1;", "p,n\n1,2\n2,1\n",
         "a group key over a join did not match by meaning");
    rows("SELECT COUNT(DISTINCT k) AS a, SUM(DISTINCT K) AS b FROM h;", "a,b\n2,1\n", "DISTINCT arguments in two cases were taken as different");
    rows("SELECT COUNT(DISTINCT h.k) AS a, SUM(DISTINCT k) AS b FROM h;", "a,b\n2,1\n", "DISTINCT arguments with and without a table were taken as different");
    rows("SELECT k, SUM(o1) AS a, SUM(O1) AS b FROM h GROUP BY k ORDER BY k;", "k,a,b\n0,3,3\n1,0,0\n", "one aggregate in two spellings was not matched");
    // One aggregate in two spellings shares one accumulator, so it fits a budget that two accumulators would exceed.
    rows(".memory 896\nSELECT SUM(o1) AS a, SUM(O1) AS b FROM h;", "a,b\n3,3\n", "one aggregate in two spellings took two accumulators");
    // Different expressions stay apart, and a subquery keeps its own columns.
    error("SELECT k + 2, COUNT(*) FROM h GROUP BY k + 1;", "must appear in GROUP BY", "k + 2 was matched to the group key k + 1");
    error("SELECT o1, COUNT(*) FROM h GROUP BY k;", "must appear in GROUP BY", "o1 was matched to the group key k");
    error("SELECT COUNT(DISTINCT k), SUM(DISTINCT o1) FROM h;", "DISTINCT aggregates must use the same expression",
          "different DISTINCT arguments were taken as one");
    error("SELECT s LIKE 'a%', COUNT(*) FROM h GROUP BY s LIKE 'a%' ESCAPE '!';", "must appear in GROUP BY", "LIKE with and without ESCAPE were taken as one");
    rows("SELECT k, COUNT(*) AS n FROM h GROUP BY k HAVING COUNT(*) > (SELECT COUNT(*) FROM h WHERE k = 1) ORDER BY k;", "k,n\n0,2\n",
         "a subquery's own column was taken for the outer group key");
}

void test_chained_hash_joins() {
    rqe::test::TemporaryDirectory directory;
    std::uint64_t state = 3;
    const auto next = [&state](std::uint64_t bound) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return (state >> 33) % bound;
    };
    const int customers = 20000;
    std::vector<bool> nz(customers + 1);
    std::string text = "id,first,last,email,country,city,signup,points,active,credit\n";
    for (int i = 1; i <= customers; i++) {
        nz[i] = next(5) == 0;
        text += std::to_string(i) + ",Name" + std::to_string(i % 97) + ",Last" + std::to_string(i % 89) + ",user" + std::to_string(i) +
                "@example.com," + (nz[i] ? "NZ" : "US") + ",City" + std::to_string(i % 50) + ",2022-04-22," + std::to_string(next(1000)) +
                ",true," + std::to_string(next(10000)) + ".5\n";
    }
    write(directory.path() / "c.csv", text);
    std::vector<std::uint64_t> order_customer(100001);
    text = "id,customer,date,status,ship,priority,total\n";
    for (int i = 1; i <= 100000; i++) {
        order_customer[i] = next(21000) + 1;
        text += std::to_string(i) + "," + std::to_string(order_customer[i]) + ",2023-01-04,delivered,GB," + std::to_string(next(4)) + "," +
                std::to_string(next(100000)) + ".25\n";
    }
    write(directory.path() / "o.csv", text);
    std::vector<std::uint64_t> payments_of(101001);
    text = "id,order_id,method,amount,paid,refunded\n";
    for (int i = 1; i <= 93000; i++) {
        const std::uint64_t order = next(101000) + 1;
        payments_of[order]++;
        text += std::to_string(i) + "," + std::to_string(order) + ",bank," + std::to_string(next(100000)) + ".75,2021-02-06 23:02:01,false\n";
    }
    write(directory.path() / "p.csv", text);
    // Each NZ customer gives a row per order and payment, a row for an order without payments, and a row without orders.
    std::vector<std::uint64_t> orders_of(customers + 1);
    std::uint64_t rows = 0, with_order = 0, with_payment = 0;
    for (int i = 1; i <= 100000; i++) {
        if (order_customer[i] <= static_cast<std::uint64_t>(customers) && nz[order_customer[i]]) {
            orders_of[order_customer[i]]++;
            const std::uint64_t paid = payments_of[i];
            rows += std::max<std::uint64_t>(paid, 1);
            with_order += std::max<std::uint64_t>(paid, 1);
            with_payment += paid;
        }
    }
    for (int c = 1; c <= customers; c++) {
        rows += nz[c] && orders_of[c] == 0;
    }
    const auto outcome = run(directory.path(), "CREATE DATABASE d; USE d;\nCREATE TABLE c FROM " + quoted(directory.path() / "c.csv") +
                                                   ";\nCREATE TABLE o FROM " + quoted(directory.path() / "o.csv") + ";\nCREATE TABLE p FROM " +
                                                   quoted(directory.path() / "p.csv") + ";\n.mode csv\n"
                                                   "SELECT COUNT(*), COUNT(o.id), COUNT(y.id) FROM c LEFT JOIN o ON c.id = o.customer "
                                                   "LEFT JOIN p y ON o.id = y.order_id WHERE c.country = 'NZ';\n",
                             100000000, true);
    require(outcome.code == 0 && outcome.out.ends_with("COUNT(*),COUNT(o.id),COUNT(y.id)\n" + std::to_string(rows) + "," +
                                                       std::to_string(with_order) + "," + std::to_string(with_payment) + "\n"),
            ("a chain of hash joins failed or miscounted: " + outcome.err + outcome.out).c_str());
}

// A grouping Sort over a join must keep room to sort its batch, which the join below would otherwise take between rows.
// Which budget exposes this depends on exact sizes, so a range of budgets runs, each needing the rows of a large budget.
void test_grouping_over_join_budgets() {
    rqe::test::TemporaryDirectory directory;
    std::uint64_t state = 7;
    const auto next = [&state](std::uint64_t bound) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return (state >> 33) % bound;
    };
    const char* words[] = {"apple", "Apple", "banana", "cherry", "date", "fig", "grape", "kiwi", "lemon", "mango"};
    const auto maybe = [&next](std::string value) { return next(100) < 12 ? std::string{} : value; };
    std::string t1 = "id,b,s\n";
    for (int i = 1; i <= 300; i++) {
        const std::string b = maybe(std::to_string((static_cast<double>(next(800)) - 200) / 4));
        t1 += std::to_string(i) + "," + b + "," + maybe(words[next(10)]) + "\n";
    }
    std::string t2 = "id,t1_id,c,s,d\n";
    for (int i = 1; i <= 700; i++) {
        const std::string t = maybe(std::to_string(next(330) + 1));
        const std::string c = maybe(std::to_string(next(10)));
        const std::string w = maybe(words[next(10)]);
        t2 += std::to_string(i) + "," + t + "," + c + "," + w + "," + maybe(std::to_string((static_cast<double>(next(161)) - 80) / 8)) + "\n";
    }
    write(directory.path() / "t1.csv", t1);
    write(directory.path() / "t2.csv", t2);
    const std::string query = "USE d;\n.mode csv\nSELECT (p.id % 3), (r.c % 3), MAX(DISTINCT r.id), SUM(DISTINCT r.id) FROM t1 p, t2 r "
                              "WHERE p.id = r.t1_id AND CASE WHEN r.s IS NULL THEN r.c ELSE p.id END NOT BETWEEN p.b AND COALESCE(r.d, 33.25) "
                              "GROUP BY (p.id % 3), (r.c % 3) ORDER BY 1, 2;\n";
    const auto loaded = run(directory.path(), "CREATE DATABASE d; USE d;\nCREATE TABLE t1 (id INTEGER, b DOUBLE, s TEXT) FROM " +
                                                  quoted(directory.path() / "t1.csv") +
                                                  ";\nCREATE TABLE t2 (id INTEGER, t1_id INTEGER, c INTEGER, s TEXT, d DOUBLE) FROM " +
                                                  quoted(directory.path() / "t2.csv") + ";\n");
    require(loaded.code == 0, ("the tables did not load: " + loaded.err).c_str());
    const auto expected = run(directory.path(), query);
    require(expected.code == 0 && expected.out.size() > 100, ("the query failed under a large budget: " + expected.err).c_str());
    for (std::size_t memory = 208 * 1024; memory <= 288 * 1024; memory += 4096) {
        const auto outcome = run(directory.path(), query, memory, false, false);
        require(outcome.code == 0 && outcome.out == expected.out,
                ("the grouping over a join failed or changed under " + std::to_string(memory) + " bytes: " + outcome.err).c_str());
    }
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

int main() {
    return rqe::test::run_tests({
        {"inference", test_inference},
        {"strict loading", test_strict_loading},
        {"changes and constraints", test_changes_and_constraints},
        {"queries", test_queries},
        {"subquery rules", test_subquery_rules},
        {"loading and appending", test_loading_and_appending},
        {"small budgets and conveniences", test_small_budgets_and_conveniences},
        {"shell commands", test_shell_commands},
        {"clear screen", test_clear_screen},
        {"interactive command errors", test_interactive_command_errors},
        {"expressions and NULL logic", test_expressions_and_null_logic},
        {"errors", test_errors},
        {"zero-row INSERT", test_zero_row_insert},
#if !defined(_WIN32)
        {"failed writes change nothing", test_failed_writes_change_nothing},
        {"unreadable files change nothing", test_unreadable_files_change_nothing},
#endif
        {"long table names", test_long_table_names},
        {"existing data file kept", test_existing_data_file_kept},
        {"dropped database cleanup", test_dropped_database_cleanup},
        {"unreadable scripts", test_unreadable_scripts},
        {"confirmations through throwing streams", test_confirmations_through_throwing_streams},
        {"a thrown confirmation warns", test_thrown_confirmation_warns},
        {"prompt end through throwing streams", test_prompt_end_through_throwing_streams},
        {"unwritten measurements warn", test_unwritten_measurements_warn},
        {"errors through throwing streams", test_errors_through_throwing_streams},
#if !defined(_WIN32)
        {"schema entry kept", test_schema_entry_kept},
#endif
        {"append buffer budget", test_append_buffer_budget},
        {"INSERT measurements before the change", test_insert_stats_order},
        {"output files", test_output_files},
        {"CSV round trip", test_csv_round_trip},
        {"aggregates, changes, and exports", test_aggregates_changes_and_exports},
        {"mixed DISTINCT aggregates", test_mixed_distinct_aggregates},
        {"LIKE aggregates differing only in ESCAPE", test_like_escape_aggregates},
        {"DISTINCT argument mask", test_distinct_argument_mask},
        {"iterators outlive their plans", test_iterators_outlive_plans},
        {"DISTINCT argument after NULLs", test_distinct_argument_after_nulls},
        {"DISTINCT argument allocation failure", test_distinct_argument_allocation_failure},
        {"mixed DISTINCT spilling", test_mixed_distinct_spills},
        {"mixed keys and quantified comparisons", test_mixed_keys_and_quantified},
        {"inner ON condition before an outer join", test_inner_condition_before_outer_join},
        {"ORDER BY hidden keys", test_order_by_hidden_keys},
        {"ORDER BY names", test_order_by_names},
        {"GROUP BY positions", test_group_by_positions},
        {"empty subqueries", test_empty_subqueries},
        {"damaged schema files", test_damaged_schema_files},
        {"grouping matches by meaning", test_grouping_matches_by_meaning},
        {"chained hash joins", test_chained_hash_joins},
        {"grouping over a join at every budget", test_grouping_over_join_budgets},
        {"stats", test_stats},
        {"stats format", test_stats_format},
    });
}
