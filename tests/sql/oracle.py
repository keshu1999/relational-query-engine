#!/usr/bin/env python3
"""Random queries over generated tables, run by the engine's SQL shell and by SQLite, must give the same rows.

    python3 tests/sql/oracle.py --engine build/Test.exe --work /tmp/rqe-oracle --seed 1 --queries 300

Queries stay inside the documented SQL subset and spell out what SQLite would decide differently.
LIKE is made case-sensitive in SQLite, and ANY and ALL become EXISTS tests there.
Doubles are multiples of 1/8, so sums are exact and both sides compute the same values.
Each query runs under several shell settings, and the exit status is 0 when all agree, 1 when one differs, and 77 without SQLite.
Every plan needs some least memory, so a query that runs out under a small budget is retried at twice and four times it.
It passes if its rows then match, and the report notes the budget it needed, but running out at four times the budget fails.
"""
import argparse
import math
import os
import random
import re
import shutil
import subprocess
import sys

try:
    import sqlite3
except ImportError:
    print("SKIP: this Python has no sqlite3 module")
    sys.exit(77)

SQLITE = tuple(int(part) for part in sqlite3.sqlite_version.split("."))
if SQLITE < (3, 30):
    print(f"SKIP: SQLite {sqlite3.sqlite_version} lacks NULLS FIRST and LAST")
    sys.exit(77)
# RIGHT and FULL joins arrived in SQLite 3.39.
OUTER_JOINS = ["LEFT", "RIGHT", "FULL"] if SQLITE >= (3, 39) else ["LEFT"]

WORDS = ["apple", "Apple", "banana", "cherry", "date", "fig", "grape", "kiwi", "lemon", "mango", " pad", "pad ", "A_b", "x%y"]
PATTERNS = ["a%", "A%", "%an%", "_pple", "%e", "%", "____", "%a_b%", "x%", "%y", "_", "%ap%e"]

TABLES = {
    "t1": [("id", "int"), ("a", "int"), ("b", "dbl"), ("s", "text"), ("f", "bool")],
    "t2": [("id", "int"), ("t1_id", "int"), ("c", "int"), ("s", "text"), ("d", "dbl")],
    "t3": [("k", "int"), ("s", "text"), ("n", "int")],
}
# Select aliases are often an input column's name, so ORDER BY must take the alias over the column, as SQLite does.
ALIASES = sorted({name for columns in TABLES.values() for name, _ in columns}) + ["x", "y"]
ENGINE_TYPES = {"int": "INTEGER", "dbl": "DOUBLE", "text": "TEXT", "bool": "BOOLEAN"}
SQLITE_TYPES = {"int": "INTEGER", "dbl": "REAL", "text": "TEXT", "bool": "INTEGER"}


def make_rows(rng):
    def maybe(value, chance=0.12):
        return None if rng.random() < chance else value

    t1 = [(i, maybe(rng.randint(-10, 25)), maybe(rng.randint(-200, 600) / 4), maybe(rng.choice(WORDS)), maybe(rng.random() < 0.5))
          for i in range(1, 301)]
    t2 = [(i, maybe(rng.randint(1, 330)), maybe(rng.randint(0, 9)), maybe(rng.choice(WORDS)), maybe(rng.randint(-80, 80) / 8))
          for i in range(1, 701)]
    t3 = [(maybe(rng.randint(-5, 30)), maybe(rng.choice(WORDS)), rng.randint(0, 5)) for _ in range(40)]
    return {"t1": t1, "t2": t2, "t3": t3}


def csv_field(value):
    if value is None:
        return ""
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, float):
        return repr(value)
    text = str(value)
    # Quoting every text value that is not plain keeps its spaces, commas and quotes exactly.
    if not text.isalnum():
        return '"' + text.replace('"', '""') + '"'
    return text


def parse_csv(text):
    """Records of an RFC 4180 text, where an empty unquoted field is NULL and "" is the empty string."""
    records, record, field, quoted, was_quoted, i = [], [], [], False, False, 0
    while i < len(text):
        ch = text[i]
        if quoted:
            if ch == '"' and i + 1 < len(text) and text[i + 1] == '"':
                field.append('"')
                i += 1
            elif ch == '"':
                quoted = False
            else:
                field.append(ch)
        elif ch == '"' and not field:
            quoted = was_quoted = True
        elif ch in ",\n" or (ch == "\r" and text[i + 1:i + 2] == "\n"):
            value = "".join(field)
            record.append(value if value or was_quoted else None)
            field, was_quoted = [], False
            if ch != ",":
                records.append(record)
                record = []
                i += ch == "\r"
        else:
            field.append(ch)
        i += 1
    if field or was_quoted or record:
        value = "".join(field)
        record.append(value if value or was_quoted else None)
        records.append(record)
    return records


def both(*parts):
    """Joins fragments that are either one text for both systems or an (engine, sqlite) pair."""
    return ("".join(p if isinstance(p, str) else p[0] for p in parts), "".join(p if isinstance(p, str) else p[1] for p in parts))


class Generator:
    def __init__(self, rng):
        self.rng = rng

    def pick(self, *weighted):
        total = sum(w for w, _ in weighted)
        roll = self.rng.random() * total
        for weight, choice in weighted:
            roll -= weight
            if roll < 0:
                return choice()
        return weighted[-1][1]()

    def literal(self, kind):
        if kind == "int":
            return str(self.rng.randint(-5, 25))
        if kind == "dbl":
            return self.dbl_literal()
        word = self.rng.choice(WORDS)
        return "'" + word.replace("'", "''") + "'"

    def dbl_literal(self):
        return repr(self.rng.randint(-160, 480) / 8)

    def column(self, scope, kind):
        columns = [c for c in scope if c[1] == kind]
        return self.rng.choice(columns)[0] if columns else None

    def value(self, scope, kind, depth=0):
        """An expression of the given kind, int, dbl or text, over the scope's qualified columns."""
        rng = self.rng
        column = self.column(scope, kind)
        leaf = depth >= 2 or rng.random() < 0.45
        if leaf:
            if column and rng.random() < 0.75:
                return column
            return self.literal(kind)
        sub = lambda k=kind: self.value(scope, k, depth + 1)
        if kind == "int":
            return self.pick(
                (4, lambda: both("(", sub(), f" {rng.choice(['+', '-', '*'])} ", sub(), ")")),
                (2, lambda: both("(", sub(), f" {rng.choice(['/', '%'])} ", sub(), ")")),
                (1, lambda: both("ABS(", sub(), ")")),
                (1, lambda: both("LENGTH(", sub("text"), ")")),
                (1, lambda: both("COALESCE(", sub(), ", ", sub(), ")")),
                (1, lambda: both("NULLIF(", sub(), ", ", sub(), ")")),
                (2, lambda: both("CASE WHEN ", self.condition(scope, depth + 1), " THEN ", sub(), " ELSE ", sub(), " END")),
                (1, lambda: both("(SELECT ", rng.choice(["MAX", "MIN", "COUNT"]), "(q.k) FROM t3 q WHERE ",
                                 self.condition(SUB_SCOPE, 2, subqueries=False), ")")),
            )
        if kind == "dbl":
            return self.pick(
                (3, lambda: both("(", sub(), f" {rng.choice(['+', '-'])} ", sub(), ")")),
                (2, lambda: both("(", sub("int"), " * ", sub(), ")")),
                (1, lambda: both("(", sub(), " / ", sub("int"), ")")),
                (1, lambda: both("ROUND(", sub(), ")")),
                (1, lambda: both("ABS(", sub(), ")")),
                (1, lambda: both("COALESCE(", sub(), ", ", self.dbl_literal(), ")")),
                (1, lambda: both("CASE WHEN ", self.condition(scope, depth + 1), " THEN ", sub(), " ELSE ", sub(), " END")),
            )
        return self.pick(
            (2, lambda: both(rng.choice(["LOWER(", "UPPER(", "TRIM("]), sub(), ")")),
            (2, lambda: both("(", sub(), " || ", sub(), ")")),
            (1, lambda: both("COALESCE(", sub(), ", 'none')")),
            (1, lambda: both("CASE WHEN ", self.condition(scope, depth + 1), " THEN ", sub(), " ELSE ", sub(), " END")),
        )

    def condition(self, scope, depth=0, subqueries=True):
        rng = self.rng
        kinds = sorted({c[1] for c in scope if c[1] in ("int", "dbl", "text")})
        kind = rng.choice(kinds)
        numeric = "int" if kind in ("int", "dbl") else "text"
        other = rng.choice(["int", "dbl"]) if numeric == "int" else "text"
        val = lambda k=kind: self.value(scope, k, depth + 1)
        choices = [
            (5, lambda: both(val(), f" {rng.choice(['=', '<>', '<', '<=', '>', '>='])} ", val(other))),
            (2, lambda: both(val(), rng.choice([" IS NULL", " IS NOT NULL"]))),
            (1, lambda: both(val(), rng.choice([" BETWEEN ", " NOT BETWEEN "]), val(other), " AND ", val(other))),
            (2, lambda: both(val(), rng.choice([" IN (", " NOT IN ("]), ", ".join(self.literal(kind) for _ in range(rng.randint(1, 4))), ")")),
        ]
        text_column = self.column(scope, "text")
        if text_column:
            choices.append((2, lambda: both(self.value(scope, "text", depth + 1), rng.choice([" LIKE ", " NOT LIKE "]),
                                            "'" + rng.choice(PATTERNS) + "'")))
        flag = self.column(scope, "bool")
        if flag:
            choices.append((2, lambda: rng.choice([flag, "NOT " + flag, flag + " = TRUE", flag + " IS NULL", flag + " = FALSE"])))
        if depth < 2:
            choices.append((3, lambda: both("(", self.condition(scope, depth + 1, subqueries), rng.choice([" AND ", " OR "]),
                                            self.condition(scope, depth + 1, subqueries), ")")))
            choices.append((1, lambda: both("NOT (", self.condition(scope, depth + 1, subqueries), ")")))
        if subqueries and depth < 2:
            choices.append((2, lambda: self.in_subquery(scope, depth)))
            choices.append((1, lambda: both(rng.choice(["EXISTS", "NOT EXISTS"]), " (SELECT 1 FROM t3 q WHERE ",
                                            self.condition(SUB_SCOPE, 2, subqueries=False), ")")))
            choices.append((1, lambda: self.quantified(scope, depth)))
        return self.pick(*choices)

    def in_subquery(self, scope, depth):
        kind = self.rng.choice(["int", "text"])
        column = "q.k" if kind == "int" else "q.s"
        return both(self.value(scope, kind, depth + 1), self.rng.choice([" IN ", " NOT IN "]), f"(SELECT {column} FROM t3 q WHERE ",
                    self.condition(SUB_SCOPE, 2, subqueries=False), ")")

    def quantified(self, scope, depth):
        """x op ANY or ALL over a subquery, which SQLite lacks, so its side tests the same three-valued result with EXISTS."""
        op = self.rng.choice(["=", "<>", "<", "<=", ">", ">="])
        every = self.rng.random() < 0.5
        x = self.value(scope, "int", depth + 1)
        inner = self.condition(SUB_SCOPE, 2, subqueries=False)
        x_e, x_s = x if isinstance(x, tuple) else (x, x)
        in_e, in_s = inner if isinstance(inner, tuple) else (inner, inner)
        engine = f"{x_e} {op} {'ALL' if every else 'ANY'} (SELECT q.k FROM t3 q WHERE {in_e})"
        test = f"({x_s} {op} q.k)"
        decided = f"NOT {test}" if every else test
        lite = (f"(CASE WHEN EXISTS (SELECT 1 FROM t3 q WHERE ({in_s}) AND {decided}) THEN {0 if every else 1} "
                f"WHEN EXISTS (SELECT 1 FROM t3 q WHERE ({in_s}) AND {test} IS NULL) THEN NULL ELSE {1 if every else 0} END)")
        return (engine, lite)

    def aggregate(self, scope, distinct_over=None, numeric=False):
        rng = self.rng
        if distinct_over:
            return both(rng.choice(["COUNT", "SUM", "MAX", "MIN", "AVG"]), "(DISTINCT ", distinct_over, ")")
        kind = rng.choice(["int", "dbl"] if numeric else ["int", "dbl", "text"])
        if not self.column(scope, kind):
            kind = "int"
        name = rng.choice(["COUNT", "MIN", "MAX"] + (["SUM", "AVG"] if kind != "text" else []))
        if name == "COUNT" and rng.random() < 0.4:
            return "COUNT(*)"
        return both(name, "(", self.value(scope, kind, 1), ")")


SUB_SCOPE = [("q.k", "int"), ("q.s", "text"), ("q.n", "int")]


def scope_of(table, alias):
    return [(f"{alias}.{name}", kind) for name, kind in TABLES[table]]


def other_spelling(text):
    """The same expression with its column names in capitals, which SQL reads as the same columns."""
    upper = lambda part: re.sub(r"\b[a-z]\.[a-z_][a-z0-9_]*\b", lambda match: match.group(0).upper(), part)
    return upper(text) if isinstance(text, str) else (upper(text[0]), upper(text[1]))


def alias_some(rng, items):
    """Gives about a third of the items distinct aliases and returns the aliased items with each item's alias or None."""
    names = rng.sample(ALIASES, len(items))
    aliases = [name if rng.random() < 0.35 else None for name in names]
    return [both(item, f" AS {alias}") if alias else item for item, alias in zip(items, aliases)], aliases


def order_by(rng, width, aliases=None, items=None):
    # Every column is a key, so the order is total, and a key without NULLS FIRST or LAST checks the default, which matches SQLite's.
    # Some keys name their column by its alias or repeat its expression, which must find the same column as its position.
    # A bare number would be read as a position, so only an expression over a column is repeated.
    keys = []
    for i in range(width):
        key = str(i + 1)
        if aliases and aliases[i] and rng.random() < 0.5:
            key = aliases[i]
        elif items and re.search(r"\b[a-z]\.[a-z_]", items[i] if isinstance(items[i], str) else items[i][0]) and rng.random() < 0.25:
            key = items[i]
        keys.append(both(key, f" {rng.choice(['ASC', 'DESC'])}{rng.choice(['', ' NULLS FIRST', ' NULLS LAST'])}"))
    rng.shuffle(keys)
    return both(" ORDER BY ", *sum(([k, ", "] for k in keys), [])[:-1])


def limit(rng):
    text = f" LIMIT {rng.randint(0, 40)}"
    return text + (f" OFFSET {rng.randint(1, 30)}" if rng.random() < 0.5 else "")


def make_query(gen):
    """One random query as (engine SQL, SQLite SQL, ordered), where ordered means the row order is checked."""
    rng = gen.rng
    shape = rng.choices(["select", "join", "group", "global", "distinct", "set", "semi"], [4, 4, 4, 2, 2, 2, 3])[0]
    if shape == "set":
        kinds = rng.choice([["int"], ["text"], ["int", "text"]])
        cores = []
        for _ in range(rng.randint(2, 3)):
            table = rng.choice(list(TABLES))
            scope = scope_of(table, "p")
            items = [gen.value(scope, kind) for kind in kinds]
            cores.append(both("SELECT ", *sum(([item, ", "] for item in items), [])[:-1], f" FROM {table} p WHERE ", gen.condition(scope)))
        ops = [rng.choice([" UNION ", " UNION ALL ", " INTERSECT ", " EXCEPT "]) for _ in cores[1:]]
        query = cores[0]
        for op, core in zip(ops, cores[1:]):
            query = both(query, op, core)
        ordered = rng.random() < 0.5
        if ordered:
            query = both(query, order_by(rng, len(kinds)), limit(rng) if rng.random() < 0.5 else "")
        return query + (ordered,)
    if shape in ("join", "semi") or rng.random() < 0.2:
        kind = rng.choice(["INNER", "COMMA", "THREE"] + OUTER_JOINS)
        scope = scope_of("t1", "p") + scope_of("t2", "r")
        if kind == "COMMA":
            source = "t1 p, t2 r"
            link = "p.id = r.t1_id"
        elif kind == "THREE":
            source = f"t1 p JOIN t2 r ON p.id = r.t1_id {rng.choice(['JOIN', 'LEFT JOIN'])} t3 u ON r.c = u.k"
            scope = scope + scope_of("t3", "u")
            link = None
        else:
            extra = both(" AND ", gen.condition(scope, 1, subqueries=False)) if kind == "INNER" and rng.random() < 0.3 else ""
            source = both(f"t1 p {kind} JOIN t2 r ON p.id = r.t1_id", extra)
            link = None
    else:
        table = rng.choice(list(TABLES))
        scope = scope_of(table, "p")
        source = f"{table} p"
        link = None
    conditions = [link] if link else []
    if rng.random() < 0.75:
        conditions.append(gen.condition(scope))
    if shape == "semi":
        outer = gen.column(scope, "int")
        conditions.append(gen.pick(
            (2, lambda: both(outer, rng.choice([" IN ", " NOT IN "]), "(SELECT q.k FROM t3 q WHERE ", gen.condition(SUB_SCOPE, 2, False), ")")),
            (2, lambda: both(rng.choice(["EXISTS", "NOT EXISTS"]), f" (SELECT 1 FROM t3 q WHERE q.k = {outer}",
                             both(" AND ", gen.condition(SUB_SCOPE, 2, False)) if rng.random() < 0.6 else "", ")")),
        ))
    where = both(" WHERE ", *sum(([c, " AND "] for c in conditions), [])[:-1]) if conditions else ""
    if shape == "group":
        keys = [gen.pick((3, lambda: gen.column(scope, rng.choice(["int", "text"])) or gen.column(scope, "int")),
                         (1, lambda: both("(", gen.column(scope, "int"), " % 3)")),
                         (1, lambda: both("LOWER(", gen.column(scope, "text") or "'x'", ")")))
                for _ in range(rng.randint(1, 2))]
        if rng.random() < 0.25:
            over = gen.column(scope, "int")
            # A later DISTINCT call may spell the shared argument in capitals, which is still the same argument.
            aggregates = [gen.aggregate(scope, over if i == 0 or rng.random() < 0.5 else other_spelling(over)) for i in range(rng.randint(1, 2))]
            if rng.random() < 0.5:
                aggregates.append(gen.aggregate(scope))
                rng.shuffle(aggregates)
            having = ""
        else:
            aggregates = [gen.aggregate(scope) for _ in range(rng.randint(1, 3))]
            having = ""
            if rng.random() < 0.4:
                having = both(" HAVING ", gen.aggregate(scope, numeric=True), f" {rng.choice(['>', '<', '<>', '>='])} ", str(rng.randint(-5, 40)))
        items = keys + aggregates
        named, aliases = alias_some(rng, items)
        # The keys come first in the select list, so a key can also be written as its position, or with its column names in capitals.
        written = [str(i + 1) if rng.random() < 0.3 else other_spelling(key) if rng.random() < 0.3 else key for i, key in enumerate(keys)]
        query = both("SELECT ", *sum(([i, ", "] for i in named), [])[:-1], " FROM ", source, where, " GROUP BY ",
                     *sum(([k, ", "] for k in written), [])[:-1], having)
        width = len(items)
    elif shape == "global":
        items = [gen.aggregate(scope) for _ in range(rng.randint(1, 3))]
        if rng.random() < 0.3:
            items.append(gen.aggregate(scope, gen.column(scope, "int")))
            rng.shuffle(items)
        query = both("SELECT ", *sum(([i, ", "] for i in items), [])[:-1], " FROM ", source, where)
        width = len(items)
        aliases, items = None, None
    else:
        items = [gen.value(scope, rng.choice(["int", "dbl", "text"])) for _ in range(rng.randint(1, 4))]
        distinct = "DISTINCT " if shape == "distinct" else ""
        named, aliases = alias_some(rng, items)
        query = both("SELECT ", distinct, *sum(([i, ", "] for i in named), [])[:-1], " FROM ", source, where)
        width = len(items)
    ordered = rng.random() < 0.5
    if ordered:
        query = both(query, order_by(rng, width, aliases, items), limit(rng) if rng.random() < 0.5 else "")
    return query + (ordered,)


def canonical(value, kind):
    if value is None:
        return None
    if kind == "num":
        # Adding zero makes -0 and 0 one value, as SQL compares them.
        return float(value) + 0.0
    return str(value)


def kinds_of(expected, width):
    kinds = []
    for column in range(width):
        values = [row[column] for row in expected if row[column] is not None]
        kinds.append("num" if values and all(isinstance(v, (int, float)) for v in values) else "text")
    return kinds


def same(a, b):
    if a is None or b is None:
        return a is None and b is None
    if isinstance(a, float) and isinstance(b, float):
        return math.isclose(a, b, rel_tol=1e-9, abs_tol=1e-9)
    return a == b


def compare(expected, actual, ordered):
    width = len(expected[0]) if expected else (len(actual[0]) if actual else 0)
    if len(expected) != len(actual):
        return f"expected {len(expected)} rows, got {len(actual)}"
    if any(len(row) != width for row in actual):
        return f"expected {width} columns"
    kinds = kinds_of(expected, width)
    try:
        exp = [tuple(canonical(v, k) for v, k in zip(row, kinds)) for row in expected]
        act = [tuple(canonical(v, k) for v, k in zip(row, kinds)) for row in actual]
    except ValueError as error:
        return f"a value is not a number: {error}"
    if not ordered:
        key = lambda row: tuple((v is None, "" if v is None else (f"{v:.9g}" if isinstance(v, float) else v)) for v in row)
        exp, act = sorted(exp, key=key), sorted(act, key=key)
    for i, (e, a) in enumerate(zip(exp, act)):
        if not all(same(x, y) for x, y in zip(e, a)):
            return f"{'row' if ordered else 'sorted row'} {i + 1}: expected {e}, got {a}"
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--queries", type=int, default=300)
    parser.add_argument("--show", type=int, default=10, help="failures to print in full")
    args = parser.parse_args()

    rng = random.Random(args.seed)
    work = os.path.abspath(args.work)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    rows = make_rows(rng)
    lite = sqlite3.connect(":memory:")
    lite.execute("PRAGMA case_sensitive_like = ON")
    setup = ["CREATE DATABASE oracle;", "USE oracle;"]
    for table, columns in TABLES.items():
        path = os.path.join(work, table + ".csv")
        with open(path, "w", encoding="utf-8", newline="") as out:
            out.write(",".join(name for name, _ in columns) + "\n")
            for row in rows[table]:
                out.write(",".join(csv_field(v) for v in row) + "\n")
        definition = ", ".join(f"{name} {ENGINE_TYPES[kind]}" for name, kind in columns)
        setup.append(f"CREATE TABLE {table} ({definition}) FROM '{path}';")
        lite.execute(f"CREATE TABLE {table} ({', '.join(f'{n} {SQLITE_TYPES[k]}' for n, k in columns)})")
        lite.executemany(f"INSERT INTO {table} VALUES ({', '.join('?' * len(columns))})", rows[table])
    data = os.path.join(work, "data")
    loaded = subprocess.run([args.engine, "sql", "--data", data, "-c", " ".join(setup)], capture_output=True, text=True)
    if loaded.returncode != 0:
        print("FAIL: the engine could not load the tables\n" + loaded.stdout + loaded.stderr)
        return 1

    gen = Generator(rng)
    queries = []
    for _ in range(args.queries):
        engine_sql, sqlite_sql, ordered = make_query(gen)
        try:
            expected = lite.execute(sqlite_sql).fetchall()
        except sqlite3.Error as error:
            print(f"FAIL: the generator wrote SQL that SQLite rejects ({error}):\n  {sqlite_sql}")
            return 1
        queries.append((engine_sql, sqlite_sql, ordered, expected))

    settings = {"merge": [], "hash at 64 KiB": [".join hash", ".memory 65536"], "no witnesses at 256 KiB": [".witness off", ".memory 262144"]}
    failures = []
    notes = []
    for name, commands in settings.items():
        out_dir = os.path.join(work, "out-" + name.replace(" ", "-"))
        os.makedirs(out_dir)
        start = 0
        # A failing statement ends a script, so the run resumes after the first query that wrote no result.
        while start < len(queries):
            script = os.path.join(work, "script.sql")
            with open(script, "w", encoding="utf-8") as out:
                out.write("USE oracle;\n" + "".join(c + "\n" for c in commands))
                for i in range(start, len(queries)):
                    out.write(f"{queries[i][0]} INTO '{os.path.join(out_dir, f'q{i:04d}.csv')}';\n")
            run = subprocess.run([args.engine, "sql", "--data", data, "-f", script], capture_output=True, text=True)
            stopped = next((i for i in range(start, len(queries)) if not os.path.exists(os.path.join(out_dir, f"q{i:04d}.csv"))), None)
            if stopped is None:
                break
            error = run.stderr.strip() or f"exit status {run.returncode}"
            budget = next((int(c.split()[1]) for c in commands if c.startswith(".memory ")), None)
            if "out of memory" in error and budget:
                for factor in (2, 4):
                    retry = os.path.join(work, "retry.sql")
                    with open(retry, "w", encoding="utf-8") as out:
                        larger = [f".memory {budget * factor}" if c.startswith(".memory ") else c for c in commands]
                        out.write("USE oracle;\n" + "".join(c + "\n" for c in larger))
                        out.write(f"{queries[stopped][0]} INTO '{os.path.join(out_dir, f'q{stopped:04d}.csv')}';\n")
                    subprocess.run([args.engine, "sql", "--data", data, "-f", retry], capture_output=True, text=True)
                    if os.path.exists(os.path.join(out_dir, f"q{stopped:04d}.csv")):
                        notes.append((name, stopped, f"needed {budget * factor // 1024} KiB"))
                        break
                else:
                    failures.append((name, stopped, f"out of memory even at {budget * 4 // 1024} KiB"))
            else:
                failures.append((name, stopped, "the engine failed: " + error))
            start = stopped + 1
        for i, (_, _, ordered, expected) in enumerate(queries):
            path = os.path.join(out_dir, f"q{i:04d}.csv")
            if not os.path.exists(path):
                continue
            with open(path, encoding="utf-8", newline="") as result:
                actual = parse_csv(result.read())[1:]
            reason = compare(expected, actual, ordered)
            if reason:
                failures.append((name, i, reason))

    for name, i, reason in failures[:args.show]:
        engine_sql, sqlite_sql = queries[i][0], queries[i][1]
        print(f"FAIL q{i:04d} under {name}: {reason}\n  engine: {engine_sql}" + (f"\n  sqlite: {sqlite_sql}" if sqlite_sql != engine_sql else ""))
    for name, i, note in notes:
        print(f"NOTE q{i:04d} under {name}: {note}\n  engine: {queries[i][0]}")
    total = len(queries) * len(settings)
    print(f"{total - len(failures)} of {total} query runs matched SQLite (seed {args.seed}, {len(queries)} queries, {len(settings)} settings)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
