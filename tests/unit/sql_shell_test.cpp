#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/iterator.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/sql/operators.hpp"
#include "rqe/sql/parser.hpp"
#include "rqe/sql/session.hpp"
#include "rqe/sql/shell.hpp"
#include "rqe/sql/statistics.hpp"
#include "common/execution_helpers.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <sstream>
#include <string>
#include <vector>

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
    require_error(run(directory.path(), use + "INSERT INTO t (id) VALUES (4);"), "NOT NULL constraint failed for column name",
                  "an INSERT leaving out a NOT NULL column succeeded");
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
                   "'abc' LIKE 'a%','abc' LIKE 'A%','50%' LIKE '50!%',3 NOT BETWEEN 1 AND 2\ntrue,false,true,true\n",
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
        {"output files", test_output_files},
        {"aggregates, changes, and exports", test_aggregates_changes_and_exports},
        {"mixed DISTINCT aggregates", test_mixed_distinct_aggregates},
        {"DISTINCT argument mask", test_distinct_argument_mask},
        {"DISTINCT argument after NULLs", test_distinct_argument_after_nulls},
        {"DISTINCT argument allocation failure", test_distinct_argument_allocation_failure},
        {"mixed DISTINCT spilling", test_mixed_distinct_spills},
        {"mixed keys and quantified comparisons", test_mixed_keys_and_quantified},
        {"chained hash joins", test_chained_hash_joins},
        {"grouping over a join at every budget", test_grouping_over_join_budgets},
        {"stats", test_stats},
        {"stats format", test_stats_format},
    });
}
