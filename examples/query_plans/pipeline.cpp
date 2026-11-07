#include "pipeline.hpp"
#include "witnessing.hpp"

#include "rqe/expression/parse.hpp"
#include "rqe/grouping/grouping.hpp"
#include "rqe/operator/csv_scan.hpp"
#include "rqe/operator/file_scan.hpp"
#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/sort.hpp"

#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace rqe::queries {

namespace {

std::string_view trim(std::string_view text) {
    while (!text.empty() && text.front() == ' ') {
        text.remove_prefix(1);
    }
    while (!text.empty() && text.back() == ' ') {
        text.remove_suffix(1);
    }
    return text;
}

std::vector<std::string_view> split(std::string_view text, char separator) {
    std::vector<std::string_view> items;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= text.size(); i++) {
        if (i == text.size() || text[i] == separator) {
            items.push_back(trim(text.substr(start, i - start)));
            start = i + 1;
        }
    }
    return items;
}

SortKey every_column(const Schema& schema) {
    SortKey key;
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        key.emplace_back(i);
    }
    return key;
}

bool pairs_rows(MergeJoinMode mode) {
    return mode == MergeJoinMode::Inner || mode == MergeJoinMode::LeftOuter || mode == MergeJoinMode::RightOuter ||
           mode == MergeJoinMode::FullOuter;
}

bool is_set_operation(MergeJoinMode mode) {
    return mode == MergeJoinMode::Intersect || mode == MergeJoinMode::Union || mode == MergeJoinMode::Except;
}

// Resolves a projection after a join, whose output holds the left columns and then the right ones.
std::vector<std::size_t> joined_columns(std::string_view text, const Schema& schema, std::size_t left_count) {
    std::vector<std::size_t> columns;
    for (const auto item : split(text, ',')) {
        std::size_t begin = 0;
        std::size_t end = schema.column_count();
        std::string_view name = item;
        if (item.starts_with("left.")) {
            end = left_count;
            name.remove_prefix(5);
        } else if (item.starts_with("right.")) {
            begin = left_count;
            name.remove_prefix(6);
        }
        std::vector<std::size_t> matches;
        for (std::size_t i = begin; i < end; i++) {
            if (schema.column(i).name == name) {
                matches.push_back(i);
            }
        }
        if (matches.empty()) {
            throw std::invalid_argument("unknown column '" + std::string{item} + "' in the join output");
        }
        if (matches.size() > 1) {
            throw std::invalid_argument("column '" + std::string{name} +
                                        "' is on both sides of the join, so name it left." + std::string{name} +
                                        " or right." + std::string{name});
        }
        columns.push_back(matches.front());
    }
    return columns;
}

std::unique_ptr<Plan> join(std::unique_ptr<Plan> left, const PipelineSpec& spec, const QueryOptions& options,
                           std::size_t buffer_bytes) {
    if (!spec.right) {
        throw std::invalid_argument("a join needs a right input");
    }
    auto right = make_source(*spec.right, buffer_bytes);
    SortKey left_key;
    SortKey right_key;
    if (is_set_operation(spec.mode)) {
        left_key = every_column(left->schema());
        right_key = every_column(right->schema());
    } else {
        if (spec.on.empty()) {
            throw std::invalid_argument("a join needs key pairs such as \"id = id\"");
        }
        for (const auto pair : split(spec.on, ',')) {
            const auto sides = split(pair, '=');
            if (sides.size() != 2 || sides[0].empty() || sides[1].empty()) {
                throw std::invalid_argument("join key '" + std::string{pair} + "' needs the form left = right");
            }
            left_key.emplace_back(parse_columns(sides[0], left->schema()).front());
            right_key.emplace_back(parse_columns(sides[1], right->schema()).front());
        }
    }
    return witnessed_join(witnessed_sort(std::move(left), options, left_key),
                          witnessed_sort(std::move(right), options, right_key), left_key, right_key, spec.mode,
                          options);
}

}

bool is_csv(const std::filesystem::path& path) {
    const auto extension = path.extension();
    return extension == ".csv" || extension == ".tsv";
}

std::unique_ptr<Plan> make_source(const Source& source, std::size_t buffer_bytes) {
    if (!is_csv(source.path)) {
        return std::make_unique<FileScanPlan>(source.schema, source.path, buffer_bytes);
    }
    CsvOptions options;
    options.delimiter = source.path.extension() == ".tsv" ? '\t' : ',';
    options.header = source.header;
    return std::make_unique<CsvScanPlan>(source.schema, source.path, options, buffer_bytes);
}

std::unique_ptr<Plan> make_pipeline(const PipelineSpec& spec, const QueryOptions& options, std::size_t buffer_bytes) {
    auto plan = make_source(spec.input, buffer_bytes);
    if (!spec.where.empty()) {
        const auto condition = parse_condition(spec.where, plan->schema());
        plan = witnessed_filter(std::move(plan), options, condition.predicate());
    }
    std::optional<std::size_t> left_count;
    switch (spec.operation) {
        case Operation::None:
            break;
        case Operation::Sort: {
            const SortKey key = parse_sort_key(spec.keys, plan->schema());
            plan = witnessed_sort(std::move(plan), options, key);
            break;
        }
        case Operation::Distinct:
        case Operation::Group: {
            const bool distinct = spec.operation == Operation::Distinct;
            if (!distinct && (spec.keys.empty() || spec.aggregates.empty())) {
                throw std::invalid_argument("grouping needs a key and at least one aggregate");
            }
            const SortKey key = spec.keys.empty() ? every_column(plan->schema())
                                                  : parse_sort_key(spec.keys, plan->schema());
            const auto aggregates = distinct ? std::vector<Aggregate>{}
                                             : parse_aggregates(spec.aggregates, plan->schema());
            const Grouping grouping = distinct ? Grouping::distinct() : Grouping::aggregate(aggregates);
            const auto check = distinct ? WitnessCheck::distinct(key) : WitnessCheck::grouping(key, aggregates);
            if (spec.placement == Placement::InSort) {
                plan = witness_operator(std::move(plan), options, check, [&](std::unique_ptr<Plan> input) {
                    return std::make_unique<SortPlan>(std::move(input), key, grouping);
                });
            } else {
                plan = witness_operator(witnessed_sort(std::move(plan), options, key), options, check,
                                        [&](std::unique_ptr<Plan> input) {
                    return std::make_unique<InStreamPlan>(std::move(input), key, grouping);
                });
            }
            break;
        }
        case Operation::Join: {
            const std::size_t left_columns = plan->schema().column_count();
            plan = join(std::move(plan), spec, options, buffer_bytes);
            if (pairs_rows(spec.mode)) {
                left_count = left_columns;
            }
            break;
        }
    }
    if (!spec.select.empty()) {
        const auto columns = left_count ? joined_columns(spec.select, plan->schema(), *left_count)
                                        : parse_columns(spec.select, plan->schema());
        plan = witnessed_project(std::move(plan), options, columns);
    }
    return plan;
}

}
