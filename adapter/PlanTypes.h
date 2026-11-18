// PlanTypes.h: the arguments the tests pass to your plans' constructors.
//
// Copy it into your engine's folder and include it in your plan headers.
// The tests build every query from these constructors (see README.md):
//
//   ScanPlan      (char const * path)                      a TSV table
//   ScanPlan      (unsigned long count, unsigned size)     generated rows, as in the starter
//   SortPlan      (Plan * input, std::vector<int> keys, SortMode mode = PLAIN, int counted = ALL_ROWS)
//   InStreamPlan  (Plan * input, std::vector<int> keys, SortMode mode, int counted = ALL_ROWS)
//   MergeJoinPlan (Plan * left, Plan * right, std::vector<int> leftKeys, std::vector<int> rightKeys, JoinType type = INNER)
//   MergeJoinPlan (Plan * left, Plan * right, SetType type)
//   FilterPlan    (Plan * input, int column, Op op, char const * value)
//   WitnessPlan   (Plan * input)                           checks the plan directly inside it
//   WritePlan     (Plan * input, char const * path)        a TSV result; passes the rows through
//
// These constructors are the minimum your engine must handle.  You may add
// parameters to them for more complicated tasks, each with a default value,
// so that the calls above still compile and mean the same.
//
// Optional plan (extra credit; an engine without it leaves it unsupported):
//
//   HashJoinPlan  (Plan * left, Plan * right, std::vector<int> leftKeys, std::vector<int> rightKeys, JoinType type = INNER)
//
// Witnesses: each operator has a WitnessPlan on its input(s) and one on its
// output, e.g. new WitnessPlan (new SortPlan (new WitnessPlan (input), {0})).
// A witness passes every row through unchanged and fails (throws or
// asserts) when the operator it checks is wrong (see README.md).

#ifndef CS764_PLAN_TYPES_H  // a guard, not #pragma once: your engine has a copy of this file
#define CS764_PLAN_TYPES_H

#include <vector>

// Columns are 0-based positions, given as a std::vector<int>: {0}, {2, 1}.

// FilterPlan: keep the rows whose column compares so with the value.  Values
// compare as in your sort; CONTAINS: the value occurs in the column.  A NULL
// passes only IS_NULL.  IS_NULL and NOT_NULL do not use the value (the tests
// pass "").
enum Op { EQ, NE, LT, LE, GT, GE, CONTAINS, IS_NULL, NOT_NULL };

// SortPlan and InStreamPlan:
//   PLAIN           sort only (SortPlan; never passed to InStreamPlan)
//   DISTINCT        remove duplicate rows; the tests then pass all columns as
//                   the keys
//   COUNT           one row per group of equal keys: the keys, then the count
//                   of the non-NULL values of column 'counted', or of the rows
//                   if 'counted' is ALL_ROWS
//   COUNT_DISTINCT  the count of the distinct non-NULL values of 'counted' per
//                   group, in one operator; optional, not tested here
// InStreamPlan does the same on input already sorted on its keys.
//
// If your sort or in-stream operator does more (e.g. SUM, MIN, MAX, a top-k),
// add your own modes AFTER these, in your engine's copy of this file, without
// changing or reordering these, and describe each in your README: its
// arguments, its output and how you tested it.  The tests use only the modes
// below.
enum SortMode { PLAIN, DISTINCT, COUNT, COUNT_DISTINCT /* , your modes */ };
int const ALL_ROWS = -1;  // 'counted' for count (*); otherwise the counted column

// MergeJoinPlan and HashJoinPlan: the join types and set operations of SQL
// (DIFFERENCE: the left rows that are not in the right input).
// MergeJoinPlan's inputs come sorted on the keys (set operations: on all
// columns).  RIGHT_SEMI and RIGHT_ANTI have no
// test here; they mirror the left ones.
enum JoinType { INNER, LEFT_OUTER, RIGHT_OUTER, FULL_OUTER,
	LEFT_SEMI, RIGHT_SEMI, LEFT_ANTI, RIGHT_ANTI };
enum SetType { INTERSECT, UNION, DIFFERENCE };

#endif
