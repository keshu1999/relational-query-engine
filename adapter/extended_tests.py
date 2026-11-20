"""Adds 55 tests to a copy of the public test kit, with expected results computed by SQLite.

Usage: python3 extended_tests.py KIT_FOLDER

It writes tables to data/, tests to tests/x*.cpp and expected results to expected/x*.tsv in the kit folder, which then runs them with its own make test.
Every value is text, NULL is \\N, and SQLite's semantics are the reference.
The tables, seeded for repeatable runs, hold up to 100,000 rows of values up to 300 characters with NULLs, duplicates, spaces, and quotes.
"""
import random
import sqlite3
import string
import sys
from pathlib import Path

if len(sys.argv) != 2 or not (Path(sys.argv[1]) / "TestPlans.h").is_file():
    sys.exit("usage: python3 extended_tests.py KIT_FOLDER (the folder holding the kit's TestPlans.h)")
ROOT = Path(sys.argv[1]).resolve()
DATA, TESTS, EXPECTED = ROOT / "data", ROOT / "tests", ROOT / "expected"
NULL = "\\N"
rng = random.Random(764)

# Printable characters without tab or line break, including spaces, quotes, commas and backslashes.
ALPHABET = string.ascii_letters + string.digits + " ,.;:'\"!?-_()[]{}<>/\\|@#$%^&*+=~`"


def text(low, high):
    while True:
        value = "".join(rng.choice(ALPHABET) for _ in range(rng.randint(low, high)))
        if value != NULL and value.strip() == value and value:
            return value


def maybe_null(value, rate):
    return None if rng.random() < rate else value


def write_table(name, header, rows):
    with open(DATA / f"{name}.tsv", "w", newline="\n") as out:
        out.write("\t".join(header) + "\n")
        for row in rows:
            out.write("\t".join(NULL if v is None else v for v in row) + "\n")


def make_tables():
    tables = {}
    ids = [str(1000000 + i) for i in range(120000)]
    students = []
    for i in range(100000):
        sid = rng.choice(ids[:90000]) if rng.random() < 0.02 else ids[i]
        students.append((maybe_null(sid, 0.01), text(1, 300), maybe_null(rng.choice(["freshman", "sophomore", "junior", "senior"]), 0.02)))
    tables["big_students"] = (["id", "name", "year"], students)
    enrollment = [(maybe_null(rng.choice(ids), 0.01), str(rng.randint(100, 999)), maybe_null(rng.choice("ABCDF"), 0.05))
                  for _ in range(100000)]
    tables["big_enrollment"] = (["id", "no", "grade"], enrollment)
    customers = [text(3, 40) for _ in range(500)]
    items = [text(2, 20) for _ in range(50)]
    orders = [(rng.choice(customers), rng.choice(items), maybe_null(str(rng.randint(1, 100)), 0.1)) for _ in range(100000)]
    tables["big_orders"] = (["cust", "item", "qty"], orders)
    groups = [text(1, 30) for _ in range(1000)]
    grades = [(maybe_null(rng.choice(groups), 0.01), maybe_null(str(rng.randint(1, 50)), 0.2)) for _ in range(100000)]
    tables["big_grades"] = (["B", "A"], grades)
    xs = [text(1, 200) for _ in range(20000)]
    left = [(maybe_null(rng.choice(xs), 0.01), maybe_null(str(rng.randint(1, 9)), 0.01)) for _ in range(50000)]
    right = [(maybe_null(rng.choice(xs), 0.01), maybe_null(str(rng.randint(1, 9)), 0.01)) for _ in range(50000)]
    tables["big_left_set"] = (["x", "y"], left)
    tables["big_right_set"] = (["x", "y"], right)
    tables["empty"] = (["x", "y"], [])
    tables["courses"] = (["no", "title"], [("764", "Advanced DBMS"), ("537", "Operating Systems"), ("640", "Networks"),
                                           ("320", "Data Structures"), ("111", "Unused course")])
    tables["null_keys"] = (["k", "v"], [(None, "a"), (None, "b"), ("1", None), ("1", None), (None, None), ("2", "c")])
    for name, (header, rows) in tables.items():
        write_table(name, header, rows)


def database():
    db = sqlite3.connect(":memory:")
    for path in DATA.glob("*.tsv"):
        lines = path.read_text().split("\n")
        header = lines[0].split("\t")
        db.execute(f'CREATE TABLE "{path.stem}" ({", ".join(f"c{i} TEXT" for i in range(len(header)))})')
        rows = [[None if v == NULL else v for v in line.split("\t")] for line in lines[1:] if line]
        if rows:
            db.executemany(f'INSERT INTO "{path.stem}" VALUES ({", ".join("?" * len(header))})', rows)
        db.execute(f'CREATE INDEX "{path.stem}_c0" ON "{path.stem}" (c0)')
    return db


S, E, O, G, L, R = "data/big_students.tsv", "data/big_enrollment.tsv", "data/big_orders.tsv", "data/big_grades.tsv", "data/big_left_set.tsv", "data/big_right_set.tsv"


def scan(path):
    return f'new WitnessPlan (new ScanPlan ("{path}"))'


def sort(inp, keys, mode="PLAIN", counted="ALL_ROWS"):
    return f"new WitnessPlan (new SortPlan ({inp}, {{{keys}}}, {mode}, {counted}))"


def instream(inp, keys, mode, counted="ALL_ROWS"):
    return f"new WitnessPlan (new InStreamPlan ({inp}, {{{keys}}}, {mode}, {counted}))"


def join(left, right, lk, rk, kind):
    return f"new WitnessPlan (new MergeJoinPlan ({left}, {right}, {{{lk}}}, {{{rk}}}, {kind}))"


def hashjoin(left, right, lk, rk, kind):
    return f"new WitnessPlan (new HashJoinPlan ({left}, {right}, {{{lk}}}, {{{rk}}}, {kind}))"


def setop(left, right, kind):
    return f"new WitnessPlan (new MergeJoinPlan ({left}, {right}, {kind}))"


def filt(inp, column, op, value):
    return f'new WitnessPlan (new FilterPlan ({inp}, {column}, {op}, "{value}"))'


s_by_id, e_by_id = sort(scan(S), "0"), sort(scan(E), "0")
JOINS = {"INNER": "SELECT s.*, e.* FROM big_students s JOIN big_enrollment e ON s.c0 = e.c0",
         "LEFT_OUTER": "SELECT s.*, e.* FROM big_students s LEFT JOIN big_enrollment e ON s.c0 = e.c0",
         "RIGHT_OUTER": "SELECT s.*, e.* FROM big_enrollment e LEFT JOIN big_students s ON s.c0 = e.c0",
         "FULL_OUTER": "SELECT s.*, e.* FROM big_students s LEFT JOIN big_enrollment e ON s.c0 = e.c0 UNION ALL "
                       "SELECT NULL, NULL, NULL, e.* FROM big_enrollment e WHERE NOT EXISTS (SELECT 1 FROM big_students s WHERE s.c0 = e.c0)",
         "LEFT_SEMI": "SELECT * FROM big_students s WHERE EXISTS (SELECT 1 FROM big_enrollment e WHERE e.c0 = s.c0)",
         "RIGHT_SEMI": "SELECT * FROM big_enrollment e WHERE EXISTS (SELECT 1 FROM big_students s WHERE s.c0 = e.c0)",
         "LEFT_ANTI": "SELECT * FROM big_students s WHERE NOT EXISTS (SELECT 1 FROM big_enrollment e WHERE e.c0 = s.c0)",
         "RIGHT_ANTI": "SELECT * FROM big_enrollment e WHERE NOT EXISTS (SELECT 1 FROM big_students s WHERE s.c0 = e.c0)"}

SPECS = [
    ("x01_big_sort", "100,000 rows sorted on a long string column", sort(scan(S), "1"), "1", "SELECT * FROM big_students"),
    ("x02_big_sort_compound", "100,000 rows on a three-column key", sort(scan(S), "2, 1, 0"), "2, 1, 0", "SELECT * FROM big_students"),
    ("x03_big_sort_distinct", "in-sort distinct over many duplicates", sort(scan(O), "0, 1, 2", "DISTINCT"), "0, 1, 2", "SELECT DISTINCT * FROM big_orders"),
    ("x04_big_instream_distinct", "in-stream distinct over many duplicates", instream(sort(scan(O), "0, 1, 2"), "0, 1, 2", "DISTINCT"), "0, 1, 2", "SELECT DISTINCT * FROM big_orders"),
    ("x05_big_sort_count", "in-sort count (*) per customer", sort(scan(O), "0", "COUNT"), "0", "SELECT c0, count(*) FROM big_orders GROUP BY c0"),
    ("x06_big_instream_count", "in-stream count (*) per customer", instream(sort(scan(O), "0"), "0", "COUNT"), "0", "SELECT c0, count(*) FROM big_orders GROUP BY c0"),
    ("x07_big_count_column", "count (A) group by B with NULLs in both", sort(scan(G), "0", "COUNT", "1"), "0", "SELECT c0, count(c1) FROM big_grades GROUP BY c0"),
    ("x08_big_count_compound", "count (qty) group by item, cust", sort(scan(O), "1, 0", "COUNT", "2"), "0, 1", "SELECT c1, c0, count(c2) FROM big_orders GROUP BY c1, c0"),
    ("x09_big_sort_count_distinct", "count (distinct A) group by B, mode COUNT_DISTINCT in Sort", sort(scan(G), "0", "COUNT_DISTINCT", "1"), "0", "SELECT c0, count(DISTINCT c1) FROM big_grades GROUP BY c0"),
    ("x10_big_instream_count_distinct", "count (distinct A) group by B, mode COUNT_DISTINCT in InStream", instream(sort(scan(G), "0"), "0", "COUNT_DISTINCT", "1"), "0", "SELECT c0, count(DISTINCT c1) FROM big_grades GROUP BY c0"),
    ("x11_q6_two_operators", "count (distinct A) group by B as a distinct Sort then an InStream count", instream(sort(scan(G), "0, 1", "DISTINCT"), "0", "COUNT", "1"), "0", "SELECT c0, count(DISTINCT c1) FROM big_grades GROUP BY c0"),
]
for number, (kind, query) in enumerate(JOINS.items(), start=12):
    SPECS.append((f"x{number}_big_{kind.lower()}_join", f"{kind} merge join of 100,000 by 100,000 rows", join(s_by_id, e_by_id, "0", "0", kind), "", query))
l_all, r_all = sort(scan(L), "0, 1"), sort(scan(R), "0, 1")
for number, (kind, op) in enumerate([("UNION", "UNION"), ("INTERSECT", "INTERSECT"), ("DIFFERENCE", "EXCEPT")], start=20):
    SPECS.append((f"x{number}_big_{kind.lower()}", f"{kind} of 50,000 and 50,000 rows with duplicates and NULLs", setop(l_all, r_all, kind), "", f"SELECT * FROM big_left_set {op} SELECT * FROM big_right_set"))
for number, (op, value, sql) in enumerate([("NE", "junior", "c2 <> 'junior'"), ("LT", "M", "c1 < 'M'"), ("LE", "1050000", "c0 <= '1050000'"),
                                          ("GT", "junior", "c2 > 'junior'"), ("GE", "z", "c1 >= 'z'"),
                                          ("CONTAINS", "ab", "instr(c1, 'ab') > 0"), ("NOT_NULL", "", "c0 IS NOT NULL")], start=23):
    column = 2 if "c2" in sql else 1 if "c1" in sql else 0
    SPECS.append((f"x{number}_big_filter_{op.lower()}", f"filter {op} on 100,000 rows", filt(scan(S), column, op, value), "", f"SELECT * FROM big_students WHERE {sql}"))
SPECS += [
    ("x30_q2_filters_then_join", "juniors with D grades: two filters, two sorts and a join",
     join(sort(filt(scan("data/students.tsv"), 2, "EQ", "junior"), "0"), sort(filt(scan("data/enrollment.tsv"), 2, "EQ", "D"), "0"), "0", "0", "INNER"), "",
     "SELECT s.*, e.* FROM students s JOIN enrollment e ON s.c0 = e.c0 WHERE s.c2 = 'junior' AND e.c2 = 'D'"),
    ("x31_q4_two_joins", "students, enrollment and courses: two merge joins",
     join(sort(join(sort(scan("data/students.tsv"), "0"), sort(scan("data/enrollment.tsv"), "0"), "0", "0", "INNER"), "4"), sort(scan("data/courses.tsv"), "0"), "4", "0", "INNER"), "",
     "SELECT s.*, e.*, c.* FROM students s JOIN enrollment e ON s.c0 = e.c0 JOIN courses c ON e.c1 = c.c0"),
    ("x32_big_q4_two_joins", "the two-join query over 100,000-row tables",
     join(sort(join(s_by_id, e_by_id, "0", "0", "INNER"), "4"), sort(scan("data/courses.tsv"), "0"), "4", "0", "INNER"), "",
     "SELECT s.*, e.*, c.* FROM big_students s JOIN big_enrollment e ON s.c0 = e.c0 JOIN courses c ON e.c1 = c.c0"),
    ("x33_filter_after_join", "grade A rows of a left outer join", filt(join(s_by_id, e_by_id, "0", "0", "LEFT_OUTER"), 5, "EQ", "A"), "",
     "SELECT s.*, e.* FROM big_students s LEFT JOIN big_enrollment e ON s.c0 = e.c0 WHERE e.c2 = 'A'"),
    ("x34_count_after_join", "count (*) per year of an inner join", sort(join(s_by_id, e_by_id, "0", "0", "INNER"), "2", "COUNT"), "0",
     "SELECT s.c2, count(*) FROM big_students s JOIN big_enrollment e ON s.c0 = e.c0 GROUP BY s.c2"),
    ("x35_empty_sort", "sort of a table with no rows", sort(scan("data/empty.tsv"), "0"), "0", "SELECT * FROM empty"),
    ("x36_empty_count", "count of a table with no rows", sort(scan("data/empty.tsv"), "0", "COUNT"), "0", "SELECT c0, count(*) FROM empty GROUP BY c0"),
    ("x37_empty_left_join", "left outer join with an empty right input", join(sort(scan("data/left_set.tsv"), "0"), sort(scan("data/empty.tsv"), "0"), "0", "0", "LEFT_OUTER"), "",
     "SELECT l.*, e.* FROM left_set l LEFT JOIN empty e ON l.c0 = e.c0"),
    ("x38_empty_union", "union with an empty input", setop(sort(scan("data/empty.tsv"), "0, 1"), sort(scan("data/right_set.tsv"), "0, 1"), "UNION"), "",
     "SELECT * FROM empty UNION SELECT * FROM right_set"),
    ("x39_null_keys_full_join", "full outer join on keys mostly NULL, which never match", join(sort(scan("data/null_keys.tsv"), "0"), sort(scan("data/null_keys.tsv"), "0"), "0", "0", "FULL_OUTER"), "",
     "SELECT a.*, b.* FROM null_keys a FULL JOIN null_keys b ON a.c0 = b.c0"),
    ("x40_null_keys_distinct", "distinct over rows that differ only in NULLs", sort(scan("data/null_keys.tsv"), "0, 1", "DISTINCT"), "0, 1", "SELECT DISTINCT * FROM null_keys"),
    ("x41_null_keys_count", "count (v) group by k with a NULL group", instream(sort(scan("data/null_keys.tsv"), "0"), "0", "COUNT", "1"), "0", "SELECT c0, count(c1) FROM null_keys GROUP BY c0"),
    ("x42_null_keys_intersect", "intersect treats NULLs as equal", setop(sort(scan("data/null_keys.tsv"), "0, 1"), sort(scan("data/null_keys.tsv"), "0, 1"), "INTERSECT"), "",
     "SELECT * FROM null_keys INTERSECT SELECT * FROM null_keys"),
]

# The hash join reads its inputs as the tables hold them, unsorted.
for number, (kind, query) in enumerate(JOINS.items(), start=43):
    SPECS.append((f"x{number}_big_{kind.lower()}_hash_join", f"{kind} hash join of 100,000 by 100,000 unsorted rows", hashjoin(scan(S), scan(E), "0", "0", kind), "", query))
SPECS += [
    ("x51_compound_key_hash_join", "inner hash join on two columns with duplicates and NULLs", hashjoin(scan(L), scan(R), "0, 1", "0, 1", "INNER"), "",
     "SELECT l.*, r.* FROM big_left_set l JOIN big_right_set r ON l.c0 = r.c0 AND l.c1 = r.c1"),
    ("x52_null_keys_full_hash_join", "full outer hash join on keys mostly NULL, which never match", hashjoin(scan("data/null_keys.tsv"), scan("data/null_keys.tsv"), "0", "0", "FULL_OUTER"), "",
     "SELECT a.*, b.* FROM null_keys a FULL JOIN null_keys b ON a.c0 = b.c0"),
    ("x53_count_after_hash_join", "count (*) per year of an inner hash join", sort(hashjoin(scan(S), scan(E), "0", "0", "INNER"), "2", "COUNT"), "0",
     "SELECT s.c2, count(*) FROM big_students s JOIN big_enrollment e ON s.c0 = e.c0 GROUP BY s.c2"),
    ("x54_big_q4_hash_joins", "the two-join query over 100,000-row tables as two hash joins",
     hashjoin(hashjoin(scan(S), scan(E), "0", "0", "INNER"), scan("data/courses.tsv"), "4", "0", "INNER"), "",
     "SELECT s.*, e.*, c.* FROM big_students s JOIN big_enrollment e ON s.c0 = e.c0 JOIN courses c ON e.c1 = c.c0"),
    ("x55_empty_hash_join", "left outer hash join with an empty right input", hashjoin(scan("data/left_set.tsv"), scan("data/empty.tsv"), "0", "0", "LEFT_OUTER"), "",
     "SELECT l.*, e.* FROM left_set l LEFT JOIN empty e ON l.c0 = e.c0"),
]


def write_tests(db):
    for name, description, plan, sorted_on, sql in SPECS:
        (TESTS / f"{name}.cpp").write_text(
            f"// {name}: {description}\n#include \"TestPlans.h\"\nnamespace cs764_tests {{\n"
            f"static Plan * Query ()\n{{\n\treturn new WritePlan ({plan}, \"out/{name}.tsv\");\n}}\n"
            f"Test const test = {{ \"{name}\", \"{description}\", Query, {{{sorted_on}}} }};\n}}\n")
        rows = db.execute(sql).fetchall()
        with open(EXPECTED / f"{name}.tsv", "w", newline="\n") as out:
            for row in rows:
                out.write("\t".join(NULL if v is None else str(v) for v in row) + "\n")
        print(f"{name}: {len(rows)} expected rows")


if __name__ == "__main__":
    make_tables()
    write_tests(database())
