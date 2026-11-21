#include "rqe/sql/shell.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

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
        "name,course\nAnn,540\nAnn,764\nBo,\nCy,764\nDi,\n,999\n"
        "year,COUNT(*),AVG(gpa)\njunior,2,3\nsenior,1,\n,1,3.9\n"
        "COUNT(*),COUNT(gpa),SUM(gpa),MIN(name),MAX(gpa)\n4,3,9.9,Ann,3.9\n"
        "COUNT(*),SUM(gpa)\n0,\n"
        "name\nAnn\nCy\n"
        "name\nBo\nDi\n"
        "name\nAnn\nCy\n"
        "year\n\nsenior\njunior\n"
        "id\n1\n2\n3\n4\n5\n"
        "id\n5\n3\n"
        "id\n1\n3\n"
        "id\n2\n4\n"
        "name,band\nAnn,high\nBo,none\nCy,low\nDi,high\n"
        "name\nAnn\nDi\n"
        "name\nDi\n"
        "name\nCy\nDi\n"
        "ROWNUM,name\n1,Ann\n2,Bo\n"
        "year,COUNT(DISTINCT name)\njunior,2\nsenior,1\n,1\n"
        "name\nBo\nDi\nAnn\nCy\n"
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
                   "Using database d.\nname\nDi\nCy\nBo\nAnn\ny,n\njunior,2\nsenior,1\n,1\nTable r created.\n2 rows inserted.\nname\nAnn\n",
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

void test_expressions_and_null_logic() {
    rqe::test::TemporaryDirectory directory;
    require_output(run(directory.path(), ".mode csv\n"
                                         "SELECT NULL AND FALSE, NULL OR TRUE, NOT (NULL = 1) IS NULL, 1 IN (2, NULL), 1 IN (1, NULL), NULL AND TRUE, NULL OR FALSE;\n"
                                         "SELECT 7 / 2, 7.0 / 2, 7 % 3, 1 / 0, -(-5), 2 + 3 * 4;\n"
                                         "SELECT 'ab' || 'cd', UPPER('x'), LENGTH('four'), COALESCE(NULL, 'y'), NULLIF(3, 3), ABS(-2);\n"
                                         "SELECT 'abc' LIKE 'a%', 'abc' LIKE 'A%', '50%' LIKE '50!%' ESCAPE '!', 3 NOT BETWEEN 1 AND 2;\n"),
                   "NULL AND FALSE,NULL OR TRUE,NOT (NULL = 1) IS NULL,\"1 IN (2, NULL)\",\"1 IN (1, NULL)\",NULL AND TRUE,NULL OR FALSE\n"
                   "false,true,false,,true,,\n"
                   "7 / 2,7 / 2,7 % 3,1 / 0,5,2 + (3 * 4)\n3,3.5,1,,5,14\n"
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
        {"expressions and NULL logic", test_expressions_and_null_logic},
        {"errors", test_errors},
        {"output files", test_output_files},
    });
}
