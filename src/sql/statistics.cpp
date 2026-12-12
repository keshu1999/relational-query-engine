#include "rqe/sql/statistics.hpp"

#include "rqe/sort/sort_metrics.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string_view>

namespace rqe::sql {

namespace {

constexpr std::string_view bold = "\x1b[1m";
constexpr std::string_view dim = "\x1b[2m";
constexpr std::string_view green = "\x1b[32m";
constexpr std::string_view yellow = "\x1b[33m";
constexpr std::string_view cyan = "\x1b[36m";
constexpr std::string_view magenta = "\x1b[35m";
constexpr std::string_view reset = "\x1b[0m";

// A whole number with a comma between each group of three digits.
std::string grouped(std::uint64_t value) {
    std::string digits = std::to_string(value);
    for (std::size_t i = digits.size(); i > 3; i -= 3) {
        digits.insert(i - 3, ",");
    }
    return digits;
}

std::string fixed(double value, int decimals) {
    char text[64];
    std::snprintf(text, sizeof text, "%.*f", decimals, value);
    return text;
}

std::string bytes(std::uint64_t value) {
    static constexpr const char* units[] = {"KiB", "MiB", "GiB", "TiB"};
    if (value < 1024) {
        return grouped(value) + " B";
    }
    double scaled = static_cast<double>(value) / 1024;
    std::size_t unit = 0;
    while (scaled >= 1024 && unit + 1 < std::size(units)) {
        scaled /= 1024;
        unit++;
    }
    return fixed(scaled, 1) + " " + units[unit];
}

std::string plural(std::uint64_t count, std::string_view noun, std::string_view nouns = {}) {
    if (count == 1) {
        return "1 " + std::string{noun};
    }
    return grouped(count) + " " + (nouns.empty() ? std::string{noun} + "s" : std::string{nouns});
}

class Writer {
public:
    explicit Writer(bool color) : color_(color) {}

    std::string paint(std::string_view text, std::string_view code) const {
        return color_ ? std::string{code} + std::string{text} + std::string{reset} : std::string{text};
    }

    // One line with its label padded to a common width, so every value starts in the same column.
    void line(std::string_view label, const std::string& value, std::string_view label_color = cyan) {
        std::string padded{label};
        padded.resize(std::max<std::size_t>(padded.size() + 1, 13), ' ');
        text_ += "  " + paint(padded, label_color) + value + "\n";
    }

    void title(std::string_view text) {
        text_ += paint(text, bold) + "\n";
    }

    std::string text() const {
        return text_;
    }

private:
    bool color_;
    std::string text_;
};

std::string sort_line(const SortMetrics& sort, const Writer& out) {
    // The arrow shows rows that grouping or duplicate removal merged, not a LIMIT that stopped reading early.
    std::string text = grouped(sort.input_rows);
    if (sort.collapsed_rows > 0) {
        text += " -> " + grouped(sort.input_rows - std::min(sort.collapsed_rows, sort.input_rows));
    }
    text += sort.input_rows == 1 && sort.collapsed_rows == 0 ? " row, " : " rows, ";
    if (sort.initial_run_count == 0) {
        text += out.paint("in memory", green);
    } else {
        const std::uint64_t average = sort.initial_run_rows / sort.initial_run_count;
        text += out.paint("spilled " + plural(sort.initial_run_count, "run"), yellow) + " averaging " + grouped(average) +
                " rows (" + bytes(sort.initial_run_bytes) + ")";
        if (sort.intermediate_merge_count > 0) {
            text += ", " + plural(sort.intermediate_merge_count, "intermediate merge");
        }
        text += ", final fan-in " + grouped(sort.final_fan_in);
        if (sort.prefetched_blocks > 0) {
            text += ", " + grouped(sort.prefetched_blocks) + " of " + grouped(sort.prefetched_blocks + sort.demand_blocks) +
                    " blocks read ahead";
        }
    }
    const double bound = log2_factorial(sort.input_rows);
    if (bound >= 1) {
        text += out.paint(", at least " + grouped(static_cast<std::uint64_t>(std::ceil(bound))) + " comparisons by log2(N!)", dim);
    }
    return text;
}

std::string hash_join_line(const HashJoinMetrics& join, const Writer& out) {
    std::string text = grouped(join.probe_rows) + " probe and " + grouped(join.build_rows) + " build rows, " +
                       plural(join.partitions, "partition");
    if (join.spilled_partitions == 0) {
        return text + ", " + out.paint("in memory", green);
    }
    text += ", " + out.paint(grouped(join.spilled_partitions) + " spilled", yellow) + " with " + plural(join.spilled_rows, "row");
    if (join.partition_passes > 0) {
        text += ", " + plural(join.partition_passes, "later pass", "later passes") + ", deepest " + grouped(join.deepest_pass);
    }
    return text;
}

}

void StatementStats::add(const ExecutionContext& context) {
    const ExecutionStats& from = context.stats();
    execution.rows_scanned += from.rows_scanned;
    execution.row_comparisons += from.row_comparisons;
    execution.key_column_comparisons += from.key_column_comparisons;
    execution.offset_decided_comparisons += from.offset_decided_comparisons;
    execution.bytes_read += from.bytes_read;
    execution.bytes_written += from.bytes_written;
    execution.sort_metrics.insert(execution.sort_metrics.end(), from.sort_metrics.begin(), from.sort_metrics.end());
    execution.hash_join_metrics.insert(execution.hash_join_metrics.end(), from.hash_join_metrics.begin(),
                                       from.hash_join_metrics.end());
    peak_bytes = std::max(peak_bytes, context.memory().peak_bytes());
    plans++;
}

void StatementStats::note_peak(std::size_t bytes) noexcept {
    peak_bytes = std::max(peak_bytes, bytes);
}

std::string format_stats(const StatsReport& report, bool color) {
    const ExecutionStats& stats = report.stats.execution;
    Writer out{color};
    out.title("Stats");
    out.line("Time", out.paint(fixed(report.milliseconds, 1) + " ms", magenta), magenta);
    std::string rows = grouped(stats.rows_scanned) + " scanned";
    if (report.rows_returned) {
        rows += ", " + grouped(*report.rows_returned) + " returned";
    }
    out.line("Rows", rows);
    std::string comparisons = grouped(stats.row_comparisons) + " rows, " + grouped(stats.key_column_comparisons) + " key columns";
    if (stats.offset_decided_comparisons > 0) {
        comparisons += ", " + grouped(stats.offset_decided_comparisons) + " settled by offset-value codes";
    }
    out.line("Comparisons", comparisons);
    out.line("I/O", bytes(stats.bytes_read) + " read, " + bytes(stats.bytes_written) + " written");
    const double share = report.budget_bytes ? 100.0 * static_cast<double>(report.stats.peak_bytes) / static_cast<double>(report.budget_bytes) : 0;
    out.line("Memory", bytes(report.stats.peak_bytes) + " peak of a " + bytes(report.budget_bytes) + " budget " +
                           out.paint("(" + fixed(share, 0) + "%)", share >= 90 ? yellow : green));
    for (std::size_t i = 0; i < stats.sort_metrics.size(); i++) {
        out.line("Sort " + std::to_string(i + 1), sort_line(stats.sort_metrics[i], out));
    }
    for (std::size_t i = 0; i < stats.hash_join_metrics.size(); i++) {
        out.line("Hash join " + std::to_string(i + 1), hash_join_line(stats.hash_join_metrics[i], out));
    }
    return out.text();
}

}
