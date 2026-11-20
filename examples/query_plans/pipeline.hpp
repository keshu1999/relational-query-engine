#ifndef RQE_EXAMPLES_PIPELINE_HPP
#define RQE_EXAMPLES_PIPELINE_HPP

#include "query_plans.hpp"

#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/operator/merge_join.hpp"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace rqe::queries {

// A file read as rows of a declared schema: CSV for names ending in .csv, tab-separated for .tsv, and the engine's run format otherwise.
struct Source {
    std::filesystem::path path;
    Schema schema{{}};
    // Whether a CSV file starts with a header naming the columns.
    bool header = true;
};

enum class Operation {
    None,
    Sort,
    Distinct,
    Group,
    Join
};

// One witnessed pipeline over user data: source, optional filter, one operation, and optional projection.
// The texts use the forms of rqe/expression/parse.hpp, and an empty text means the step is skipped.
struct PipelineSpec {
    Source input;
    std::string where;
    Operation operation = Operation::None;
    // The sort, distinct or group key, where an empty distinct key compares every column.
    std::string keys;
    std::string aggregates;
    Placement placement = Placement::InSort;
    std::optional<Source> right;
    // Join key pairs such as "id = student_id, no = course_no".
    // Set operations always compare every column.
    std::string on;
    MergeJoinMode mode = MergeJoinMode::Inner;
    // Joins the unsorted inputs with a hash join instead of sorting both for a merge join, which set operations still need.
    bool hash = false;
    // After a join, names may be qualified as left.name or right.name, and plain names must be unambiguous.
    std::string select;
};

// Whether a path names a CSV file, by a .csv or tab-separated .tsv extension in any case, and the delimiter that extension implies.
[[nodiscard]] bool is_csv(const std::filesystem::path& path);
[[nodiscard]] char csv_delimiter(const std::filesystem::path& path);

[[nodiscard]] std::unique_ptr<Plan> make_source(const Source& source, std::size_t buffer_bytes);

// Throws invalid_argument for texts that do not parse or name unknown columns.
[[nodiscard]] std::unique_ptr<Plan> make_pipeline(const PipelineSpec& spec, const QueryOptions& options,
                                                  std::size_t buffer_bytes);

}

#endif
