// The plan classes the public test kit builds its queries from, mapped onto this engine's operators.
// A test builds a tree of these plans, and init() turns that tree into the engine's plan, witnesses included, and runs it.
// Each plan owns its inputs, as the kit expects, and every row comes from the engine's operators.
#pragma once

// The kit's optional plan, which this engine has, so its tests run rather than report it unsupported.
#define CS764_HAS_HASH_JOIN 1

#include "PlanTypes.h"
#include "rqe/execution/plan.hpp"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// One result row, each value as text or empty for NULL.
class Record {
public:
    explicit Record(std::vector<std::optional<std::string>> values) : values_(std::move(values)) {}

    [[nodiscard]] const std::vector<std::optional<std::string>>& values() const noexcept { return values_; }

private:
    std::vector<std::optional<std::string>> values_;
};

// The rows of a running plan, handed over one at a time and owned by the caller, then NULL.
class Iterator {
public:
    virtual ~Iterator() = default;
    virtual Record* next() = 0;
};

// A node of the tree a test builds.
class Plan {
public:
    virtual ~Plan() = default;

    // Builds the engine plan for this subtree and opens it in its own execution context, whose budget is MEMORY_SIZE.
    // A failure, such as a witness rejecting an operator's result, throws.
    [[nodiscard]] Iterator* init() const;

    // The engine plan for this subtree, with no witnesses of its own.
    [[nodiscard]] virtual std::unique_ptr<rqe::Plan> build() const = 0;

    // The engine plan between the input and output witnesses of the operator at this node, for a WitnessPlan just above it.
    // A node that is not an operator, such as a scan, has nothing to check and builds as usual.
    [[nodiscard]] virtual std::unique_ptr<rqe::Plan> build_witnessed() const { return build(); }
};

namespace cs764_tests {

// A table in the kit's format, every column a nullable string, or count generated rows of one random string of size letters.
class ScanPlan : public ::Plan {
public:
    explicit ScanPlan(char const* path);
    ScanPlan(unsigned long count, unsigned size);

    [[nodiscard]] std::unique_ptr<rqe::Plan> build() const override;

private:
    std::optional<std::string> path_;
    unsigned long count_ = 0;
    unsigned size_ = 0;
};

// Sort, with duplicate removal or a count per group inside the sort when the mode asks for one.
class SortPlan : public ::Plan {
public:
    SortPlan(::Plan* input, std::vector<int> const& keys, SortMode mode = PLAIN, int counted = ALL_ROWS);

    [[nodiscard]] std::unique_ptr<rqe::Plan> build() const override;
    [[nodiscard]] std::unique_ptr<rqe::Plan> build_witnessed() const override;

private:
    [[nodiscard]] std::unique_ptr<rqe::Plan> make(bool witnessed) const;

    std::unique_ptr<::Plan> input_;
    std::vector<int> keys_;
    SortMode mode_;
    int counted_;
};

// Duplicate removal or a count per group over input already sorted on the keys.
class InStreamPlan : public ::Plan {
public:
    InStreamPlan(::Plan* input, std::vector<int> const& keys, SortMode mode, int counted = ALL_ROWS);

    [[nodiscard]] std::unique_ptr<rqe::Plan> build() const override;
    [[nodiscard]] std::unique_ptr<rqe::Plan> build_witnessed() const override;

private:
    [[nodiscard]] std::unique_ptr<rqe::Plan> make(bool witnessed) const;

    std::unique_ptr<::Plan> input_;
    std::vector<int> keys_;
    SortMode mode_;
    int counted_;
};

// A join on paired keys, or a set operation over every column, of two inputs sorted on those columns.
class MergeJoinPlan : public ::Plan {
public:
    MergeJoinPlan(::Plan* left, ::Plan* right, std::vector<int> const& leftKeys, std::vector<int> const& rightKeys,
                  JoinType type = INNER);
    MergeJoinPlan(::Plan* left, ::Plan* right, SetType type);

    [[nodiscard]] std::unique_ptr<rqe::Plan> build() const override;
    [[nodiscard]] std::unique_ptr<rqe::Plan> build_witnessed() const override;

private:
    [[nodiscard]] std::unique_ptr<rqe::Plan> make(bool witnessed) const;

    std::unique_ptr<::Plan> left_;
    std::unique_ptr<::Plan> right_;
    std::vector<int> left_keys_;
    std::vector<int> right_keys_;
    JoinType join_ = INNER;
    std::optional<SetType> set_;
};

// The rows whose column compares with the value as the operator says, where a NULL passes only IS_NULL.
class FilterPlan : public ::Plan {
public:
    FilterPlan(::Plan* input, int column, Op op, char const* value);

    [[nodiscard]] std::unique_ptr<rqe::Plan> build() const override;
    [[nodiscard]] std::unique_ptr<rqe::Plan> build_witnessed() const override;

private:
    [[nodiscard]] std::unique_ptr<rqe::Plan> make(bool witnessed) const;

    std::unique_ptr<::Plan> input_;
    int column_;
    Op op_;
    std::string value_;
};

// Places the operator directly inside it between the engine's input and output witnesses.
// A witness on a witness adds nothing, and one on a scan or a write passes the rows through.
class WitnessPlan : public ::Plan {
public:
    explicit WitnessPlan(::Plan* input);

    [[nodiscard]] std::unique_ptr<rqe::Plan> build() const override;

private:
    std::unique_ptr<::Plan> input_;
};

// Writes the rows that pass through it to a file in the kit's result format, creating the file even for no rows.
class WritePlan : public ::Plan {
public:
    WritePlan(::Plan* input, char const* path);

    [[nodiscard]] std::unique_ptr<rqe::Plan> build() const override;

private:
    std::unique_ptr<::Plan> input_;
    std::string path_;
};

// A join on paired keys of two inputs in any order, with MergeJoinPlan's arguments and rows, in no particular order.
class HashJoinPlan : public ::Plan {
public:
    HashJoinPlan(::Plan* left, ::Plan* right, std::vector<int> const& leftKeys, std::vector<int> const& rightKeys,
                 JoinType type = INNER);

    [[nodiscard]] std::unique_ptr<rqe::Plan> build() const override;
    [[nodiscard]] std::unique_ptr<rqe::Plan> build_witnessed() const override;

private:
    [[nodiscard]] std::unique_ptr<rqe::Plan> make(bool witnessed) const;

    std::unique_ptr<::Plan> left_;
    std::unique_ptr<::Plan> right_;
    std::vector<int> left_keys_;
    std::vector<int> right_keys_;
    JoinType join_;
};

}
