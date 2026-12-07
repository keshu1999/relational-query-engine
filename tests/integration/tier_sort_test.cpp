#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/storage/tier_run.hpp"
#include "witnessing.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>

// Only this test executable interposes fflush on the statically linked engine.
static thread_local bool fail_next_close = false;
static thread_local bool invalidated = false;

extern "C" int fflush(std::FILE* file) {
    static const auto real_flush = reinterpret_cast<int (*)(std::FILE*)>(dlsym(RTLD_NEXT, "fflush"));
    if (!real_flush) std::abort();
    const int result = real_flush(file);
    if (fail_next_close && result == 0 && file) {
        const auto fd = fileno(file);
        struct stat status{};
        if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && status.st_size > 0) {
            fail_next_close = false;
            invalidated = ::close(fd) == 0;
        }
    }
    return result;
}
#endif

namespace {
using namespace rqe;
using namespace rqe::test;
namespace fs = std::filesystem;

struct Roots {
    TemporaryDirectory parent;
    fs::path ssd = parent.path() / "ssd";
    fs::path hdd = parent.path() / "hdd";
    fs::path legacy = parent.path() / "old";
    Roots() {
        for (const auto& p : {ssd, hdd, legacy}) {
            fs::create_directory(p);
            std::ofstream{p / "keep"}.put('x');
        }
    }
    ExecutionOptions options(std::uint64_t fast, std::uint64_t slow, std::size_t ram = 65536) const {
        ExecutionOptions options{ram, legacy, 42, false};
        options.storage_tiers = StorageTierOptions{{ssd, fast, 256}, {hdd, slow, 512}};
        return options;
    }
};

std::uint64_t disk_bytes(const fs::path& root) {
    std::uint64_t bytes = 0;
    for (const auto& entry : fs::directory_iterator(root)) {
        if (entry.path().filename() != "keep") {
            require(entry.file_size() > 0, "abandoned empty file");
            bytes += entry.file_size();
        }
    }
    require(fs::file_size(root / "keep") == 1, "unrelated file removed");
    return bytes;
}

const Schema schema{{{"key", DataType::Int64}, {"id", DataType::Int64}}};
const SortKey key{KeyColumn{0}};
enum class Shape { Repeated, Rising, Falling };

struct Input {
    std::vector<Row> rows;
    std::vector<Row> expected;
    Input(int n, Shape shape = Shape::Repeated) {
        for (int id = 0; id < n; ++id) {
            int k = (id * 19) % 31;
            if (shape == Shape::Rising) k = id / 2;
            if (shape == Shape::Falling) k = -id;
            rows.push_back(Row{{Value{k}, Value{id}}});
        }
        expected = rows;
        std::stable_sort(expected.begin(), expected.end(), [](const Row& a, const Row& b) {
            return std::get<std::int64_t>(a.value(0).storage()) < std::get<std::int64_t>(b.value(0).storage());
        });
    }
    std::unique_ptr<Iterator> open(ExecutionContext& context) const {
        auto plan = queries::witnessed_sort(std::make_unique<ScanPlan>(schema, rows), {}, key);
        auto iter = plan->make_iterator(context);
        iter->open();
        return iter;
    }
    void drain(Iterator& it, std::size_t first = 0) const {
        Row out;
        for (std::size_t i = first; i < expected.size(); ++i) {
            require(it.next(out), "tier sort lost a row");
            check_row(out, expected[i]);
        }
        require(!it.next(out), "tier sort added a row");
    }
};

void check_live(const StorageTier& t, std::uint64_t expected) {
    require(t.quota().live_bytes() == expected && t.quota().reserved_bytes() == 0 &&
            disk_bytes(t.root()) == expected, "tier ledger disagrees with files or expected placement");
}

void test_placement() {
    Roots roots;
    constexpr std::uint64_t ample = 1024 * 1024;
    for (const Shape shape : {Shape::Repeated, Shape::Rising, Shape::Falling}) {
        // Calibrate against this implementation's row and path sizes.
        int count = 80;
        std::vector<std::uint64_t> sizes;
        for (; count <= 1600; count += 16) {
            ExecutionContext c{roots.options(ample, ample)};
            auto it = Input{count, shape}.open(c);
            const auto& m = c.stats().sort_metrics.back();
            if (m.initial_run_count >= 2) {
                for (const auto& run : m.initial_runs) {
                    sizes.push_back(RunFileSize{schema}.bytes() + 16 * run.rows + run.bytes);
                }
                it->close();
                break;
            }
            it->close();
        }
        require(sizes.size() >= 2, "could not form two initial runs");
        const auto first = sizes.front();
        Input input{count, shape};
        for (const std::uint64_t limit : std::vector<std::uint64_t>{0,first-1,first,first+1,ample}) {
            ExecutionContext c{roots.options(limit, ample)};
            c.run_with_checked_storage([&] {
                auto it = input.open(c);
                std::uint64_t ssd = 0, hdd = 0;
                for (auto size : sizes) {
                    if (size <= limit - ssd) ssd += size;
                    else hdd += size;
                }
                auto& tiers = c.storage_tiers();
                check_live(tiers.ssd(), ssd);
                check_live(tiers.hdd(), hdd);
                input.drain(*it);
                const auto& m = c.stats().sort_metrics.back();
                require(!m.intermediate_merge_count && !m.read_ahead_buffers, "tiered single merge used an intermediate or prefetch");
                if (shape != Shape::Repeated) require(m.chained_runs > 0, "presorted runs did not exercise a chain reader");
                require(tiers.ssd().transfers().bytes_read == ssd && tiers.hdd().transfers().bytes_read == hdd &&
                        tiers.ssd().transfers().bytes_written == ssd && tiers.hdd().transfers().bytes_written == hdd,
                        "single merge did not read and write each tier exactly once");
                it->close();
            });
            require(!disk_bytes(roots.ssd) && !disk_bytes(roots.hdd) && !disk_bytes(roots.legacy), "placement leaked files");
        }
    }
}

// Interleaved groups occur in multiple initial runs.
// Their last merge streams directly from both tiers.
void test_grouped_runs() {
    Roots roots;
    const Schema fields{{{"g", DataType::Int64}, {"text", DataType::String, true}}};
    const auto grouping = Grouping::aggregate({Aggregate::count_rows("n"), Aggregate::min(1, "lo"), Aggregate::max(1, "hi")});
    struct Expected { std::int64_t count = 0; std::optional<std::string> lo, hi; };
    std::vector<Row> rows;
    std::map<int, Expected> groups;
    int count = 0;
    std::uint64_t first = 0;
    while (count < 2200) {
        for (int more = 0; more < 32; ++more, ++count) {
            const int g = count % 5 ? (count * 71) % 800 : 1;
            auto& e = groups[g];
            ++e.count;
            auto value = Value::null(DataType::String);
            if (g % 17 && count % 7) {
                const std::string label = std::to_string(count % 41) + std::string(count % 43, 'a');
                value = Value{label};
                if (!e.lo || label < *e.lo) e.lo = label;
                if (!e.hi || label > *e.hi) e.hi = label;
            }
            rows.push_back(Row{{Value{g}, std::move(value)}});
        }
        SortPlan sample{std::make_unique<ScanPlan>(fields, rows), key, grouping};
        ExecutionContext c{roots.options(1000000, 1000000, 262144)};
        auto it = sample.make_iterator(c);
        it->open();
        const auto& m = c.stats().sort_metrics.back();
        if (m.initial_run_count >= 2) {
            const auto& r = m.initial_runs.front();
            GroupReducer reducer{fields, key, grouping};
            first = RunFileSize{reducer.intermediate_schema()}.bytes() + r.bytes + 16 * r.rows;
        }
        it->close();
        if (first) break;
    }
    require(first > 0, "grouped fixture did not form two runs");
    SortPlan plan{std::make_unique<ScanPlan>(fields, std::move(rows)), key, grouping};
    ExecutionContext c{roots.options(first, 1000000, 262144)};
    c.run_with_checked_storage([&] {
        auto it = plan.make_iterator(c);
        it->open();
        check_live(c.storage_tiers().ssd(), first);
        require(disk_bytes(roots.hdd) > 0 && !c.stats().sort_metrics.back().intermediate_merge_count,
                "grouped fixture did not stream a mixed final merge");
        Row out;
        for (const auto& [g, e] : groups) {
            require(it->next(out), "missing group");
            check_row(out, Row{{Value{g}, Value{e.count}, e.lo ? Value{*e.lo} : Value::null(DataType::String),
                                e.hi ? Value{*e.hi} : Value::null(DataType::String)}});
        }
        require(!it->next(out), "extra output group");
        it->close();
    });
}

struct MergeOutcome {
    std::uint64_t merges = 0, ssd_written = 0, hdd_written = 0;
    std::string error;
};

// Sorts with intermediate merges, checking every row, each tier's peak against its capacity, and that no file stays behind.
MergeOutcome merge_sort(const Roots& roots, const Input& input, std::uint64_t ssd, std::uint64_t hdd) {
    MergeOutcome outcome;
    ExecutionContext c{roots.options(ssd, hdd, 16384)};
    try {
        c.run_with_checked_storage([&] {
            auto it = input.open(c);
            input.drain(*it);
            outcome.merges = c.stats().sort_metrics.back().intermediate_merge_count;
            it->close();
        });
    } catch (const std::length_error& error) {
        outcome.error = error.what();
    }
    auto& tiers = c.storage_tiers();
    outcome.ssd_written = tiers.ssd().transfers().bytes_written;
    outcome.hdd_written = tiers.hdd().transfers().bytes_written;
    require(tiers.ssd().quota().peak_bytes() <= ssd && tiers.hdd().quota().peak_bytes() <= hdd, "a tier went over its capacity");
    require(!disk_bytes(roots.ssd) && !disk_bytes(roots.hdd) && !disk_bytes(roots.legacy), "intermediate merges leaked files");
    return outcome;
}

// Intermediate merges reserve their output beside their live inputs, on SSD while it fits and on HDD after.
void test_intermediate_merges() {
    Roots roots;
    const Input input{3000};
    const auto ample = merge_sort(roots, input, 4000000, 4000000);
    require(ample.error.empty() && ample.merges > 0 && ample.ssd_written > 0 && !ample.hdd_written,
            "ample tiers did not merge on SSD alone");
    // Presorted input forms chains, which a window inside one chain must keep, and falling input reads them in reverse.
    for (const Shape shape : {Shape::Rising, Shape::Falling}) {
        const auto chained = merge_sort(roots, Input{3000, shape}, 4000000, 4000000);
        require(chained.error.empty(), ("a presorted tiered sort failed: " + chained.error).c_str());
    }
    std::uint64_t ssd_peak = 0;
    {
        ExecutionContext c{roots.options(4000000, 4000000, 16384)};
        c.run_with_checked_storage([&] {
            auto it = input.open(c);
            input.drain(*it);
            it->close();
        });
        ssd_peak = c.storage_tiers().ssd().quota().peak_bytes();
    }
    const auto mixed = merge_sort(roots, input, ssd_peak / 2, 4000000);
    require(mixed.error.empty() && mixed.merges > 0 && mixed.ssd_written > 0 && mixed.hdd_written > 0,
            "an SSD too small for every run did not merge across both tiers");
    // On HDD alone every capacity either sorts correctly or names the quota that stopped it, and some stop at a merge.
    bool sorted = false, stopped = false;
    for (const std::uint64_t cap : {ssd_peak, ssd_peak - 1, ssd_peak / 2, ssd_peak / 4, ssd_peak / 8}) {
        const auto outcome = merge_sort(roots, input, 0, cap);
        require(!outcome.ssd_written, "a disabled SSD was written");
        if (outcome.error.empty()) {
            sorted = true;
        } else {
            require(outcome.error.find("Sort intermediate merge requires") != std::string::npos ||
                        outcome.error.find("Sort run requires") != std::string::npos,
                    ("a full HDD failed for another reason: " + outcome.error).c_str());
            stopped = stopped || outcome.error.find("Sort intermediate merge requires") != std::string::npos;
        }
    }
    require(sorted && stopped, "the HDD sweep never sorted or never ran out of room for a merge");
}

// Grouped partials combine across intermediate merges on the tiers and still give each group's count and extremes.
void test_grouped_merges() {
    Roots roots;
    const Schema fields{{{"g", DataType::Int64}, {"text", DataType::String, true}}};
    const auto grouping = Grouping::aggregate({Aggregate::count_rows("n"), Aggregate::min(1, "lo"), Aggregate::max(1, "hi")});
    struct Expected { std::int64_t count = 0; std::optional<std::string> lo, hi; };
    std::vector<Row> rows;
    std::map<int, Expected> groups;
    for (int i = 0; i < 6000; ++i) {
        const int g = (i * 71) % 1500;
        auto& e = groups[g];
        ++e.count;
        auto value = Value::null(DataType::String);
        if (i % 7) {
            const std::string label = std::to_string(i % 41) + std::string(i % 23, 'a');
            value = Value{label};
            if (!e.lo || label < *e.lo) e.lo = label;
            if (!e.hi || label > *e.hi) e.hi = label;
        }
        rows.push_back(Row{{Value{g}, std::move(value)}});
    }
    SortPlan plan{std::make_unique<ScanPlan>(fields, std::move(rows)), key, grouping};
    ExecutionContext c{roots.options(4000000, 4000000, 16384)};
    c.run_with_checked_storage([&] {
        auto it = plan.make_iterator(c);
        it->open();
        require(c.stats().sort_metrics.back().intermediate_merge_count > 0, "grouped fixture did not merge before its final merge");
        Row out;
        for (const auto& [g, e] : groups) {
            require(it->next(out), "missing group");
            check_row(out, Row{{Value{g}, Value{e.count}, e.lo ? Value{*e.lo} : Value::null(DataType::String),
                                e.hi ? Value{*e.hi} : Value::null(DataType::String)}});
        }
        require(!it->next(out), "extra output group");
        it->close();
    });
    require(!disk_bytes(roots.ssd) && !disk_bytes(roots.hdd) && !disk_bytes(roots.legacy), "grouped merges leaked files");
}

// Sort plans each tier run's memory from estimates, so a budget sweep down to the tiered floor must sort correctly throughout.
// Below about 8.5 KiB not even a row fits beside a tier writer, and Sort refuses at admission instead.
void test_budget_sweep() {
    Roots roots;
    const Input input{3000};
    for (const std::size_t ram : {9216u, 10240u, 12288u, 16384u, 24576u, 32768u, 65536u}) {
        for (const std::uint64_t ssd : {std::uint64_t{4000000}, std::uint64_t{65536}}) {
            ExecutionContext c{roots.options(ssd, 4000000, ram)};
            c.run_with_checked_storage([&] {
                auto it = input.open(c);
                input.drain(*it);
                it->close();
            });
            require(c.storage_tiers().ssd().quota().peak_bytes() <= ssd, "a budget sweep overfilled the SSD");
        }
    }
    require(!disk_bytes(roots.ssd) && !disk_bytes(roots.hdd) && !disk_bytes(roots.legacy), "the budget sweep leaked files");
}

void test_pressure() {
    Roots roots;
    Input input{120};
    std::uint64_t first_size = 0;
    {
        ExecutionContext c{roots.options(1000000, 1000000)};
        auto it = input.open(c);
        Row out;
        require(it->next(out) && it->release_memory(2300) > 0, "pressure fixture did not release rows");
        first_size = disk_bytes(roots.ssd);
        it->close();
    }
    require(first_size > 1, "first tail size was zero");
    for (bool refuse : {false,true}) {
        ExecutionContext c{roots.options(first_size, refuse ? 1 : 1000000)};
        c.run_with_checked_storage([&] {
            auto it = input.open(c);
            require(!c.stats().sort_metrics.back().initial_run_count, "pressure fixture spilled before release");
            Row out;
            require(it->next(out), "no first row");
            check_row(out, input.expected.front());
            const auto release = [&] {
                const auto before = c.memory().used_bytes();
                const auto reported = it->release_memory(2300);
                require(before == c.memory().used_bytes() + reported, "release did not report exact net RAM");
                return reported;
            };
            require(release() > 0, "first pressure spill freed nothing");
            auto& tiers = c.storage_tiers();
            check_live(tiers.ssd(), first_size);
            const auto count = c.stats().sort_metrics.back().initial_run_count;
            require((release() == 0) == refuse, "second release ignored its disk capacity");
            const auto hdd_runs = std::count_if(fs::directory_iterator(roots.hdd), fs::directory_iterator{},
                                                [](const auto& file) { return file.path().extension() == ".run"; });
            require(c.stats().sort_metrics.back().initial_run_count == count + static_cast<std::uint64_t>(hdd_runs),
                    "invalid tail publication count");
            const auto second_size = disk_bytes(roots.hdd);
            require((second_size == 0) == refuse, "second pressure tail used the wrong root");
            check_live(tiers.hdd(), second_size);
            input.drain(*it, 1);
            require(tiers.ssd().transfers().bytes_read == first_size && tiers.hdd().transfers().bytes_read == second_size,
                    "tail reader bypassed its tier");
            it->close();
        });
        require(c.memory().used_bytes() == 0 && !disk_bytes(roots.legacy), "pressure fixture leaked resources");
    }
}

void test_scope_and_failures() {
    Roots roots;
    Input small{32};
    auto opts = roots.options(100,100,16384);
    opts.storage_tiers->ssd.directory /= "missing";
    opts.storage_tiers->hdd.directory /= "missing";
    ExecutionContext memory_only{opts};
    memory_only.run_with_checked_storage([&] {
        auto it = small.open(memory_only);
        small.drain(*it);
        it->close();
    });
    require(memory_only.stats().bytes_written == 0, "RAM-only sort accessed disk");

    Input large{3000};
    ExecutionContext full{roots.options(1,1)};
    require_throws_with<std::length_error>([&] {
        full.run_with_checked_storage([&] { (void)large.open(full); });
    }, "SSD available 1, HDD available 1", "required spill ignored finite quotas");
    require(full.stats().sort_metrics.empty() && !full.stats().bytes_written, "refused spill wrote bytes or published metrics");
    ExecutionContext merged{roots.options(2000000,2000000,16384)};
    merged.run_with_checked_storage([&] {
        auto it = large.open(merged);
        large.drain(*it);
        require(merged.stats().sort_metrics.back().intermediate_merge_count > 0, "tiered sort did not merge runs before its final merge");
        it->close();
    });
    require(!disk_bytes(roots.legacy) && !disk_bytes(roots.ssd) && !disk_bytes(roots.hdd), "merged sort leaked files");

    Input rows{60};
    std::uint64_t one_tail = 0;
    {
        ExecutionContext single{roots.options(200000,200000)};
        auto it = rows.open(single);
        require(it->release_memory(512) > 0, "sibling calibration did not release memory");
        one_tail = disk_bytes(roots.ssd);
        it->close();
    }
    ExecutionContext siblings{roots.options(one_tail,200000)};
    siblings.run_with_checked_storage([&] {
        auto a = rows.open(siblings);
        auto b = rows.open(siblings);
        require(a->release_memory(512) && b->release_memory(512), "sibling fixture did not spill both roots");
        auto& tiers = siblings.storage_tiers();
        check_live(tiers.ssd(), one_tail);
        check_live(tiers.hdd(), one_tail);
        a->close();
        check_live(tiers.ssd(), 0);
        check_live(tiers.hdd(), one_tail);
        rows.drain(*b);
        b->close();
    });
    // A scope that succeeds while a run is still held reports it, so a leaked handle cannot pass silently.
    // The context comes first, so a failing check unwinds the iterator before the context it uses.
    ExecutionContext leaked{roots.options(200000, 200000)};
    std::unique_ptr<Iterator> kept;
    require_throws_with<std::logic_error>([&] {
        leaked.run_with_checked_storage([&] {
            kept = rows.open(leaked);
            require(kept->release_memory(512) > 0, "leak fixture did not spill a tail");
        });
    }, "still has live writers, runs or readers", "a successful scope ignored a run it still held");
    kept->close();
    kept.reset();
    leaked.check_storage_cleanup();
    require(!disk_bytes(roots.ssd) && !disk_bytes(roots.hdd), "the held run leaked after it closed");
}
#if defined(__unix__) || defined(__APPLE__)
void test_writer_close_error() {
    Roots roots;
    Input input{80};
    ExecutionContext c{roots.options(200000,200000)};
    auto it = input.open(c);
    require(disk_bytes(roots.ssd) == 0, "close fixture spilled before injection");
    fail_next_close = true;
    try {
        (void)it->release_memory(512);
        throw std::runtime_error("published output after its close failed");
    } catch (const fs::filesystem_error& e) {
        require(invalidated && e.code().value() == EBADF && e.path1().parent_path() == roots.ssd &&
                std::string(e.what()).find("Cannot close run file") != std::string::npos, "fault did not reach actual writer close");
    }
    require(!c.stats().sort_metrics.back().initial_run_count && c.stats().bytes_written > 0, "unsuccessful close published a tail");
    check_live(c.storage_tiers().ssd(), 0);
    input.drain(*it);
    it->close();
    c.check_storage_cleanup();
}
#endif

void test_failed_tail_preparation() {
    Roots roots;
    Input input{80};
    ExecutionContext c{roots.options(200000,200000)};
    auto& tiers = c.storage_tiers();
    auto it = input.open(c);
    {
        auto pressure = c.memory().reserve(c.memory().remaining_bytes());
        require(it->release_memory(512) == 0, "allocation failure discarded resident rows");
    }
    check_live(tiers.ssd(), 0);
    // Replace the empty target directory after binding it to induce a real creation failure.
    auto saved = roots.parent.path() / "moved";
    fs::rename(roots.ssd, saved);
    std::ofstream{roots.ssd}.put('x');
    require_throws<fs::filesystem_error>([&] { (void)it->release_memory(512); }, "file creation error was hidden");
    fs::remove(roots.ssd);
    fs::rename(saved, roots.ssd);
    check_live(tiers.ssd(), 0);
    check_live(tiers.hdd(), 0);
    require(!c.stats().sort_metrics.back().initial_run_count, "failed tail preparation published a descriptor");
    input.drain(*it);
    it->close();
    c.check_storage_cleanup();
}

void test_cleanup_during_exception() {
    Roots roots;
    Input input{80};
    ExecutionContext c{roots.options(200000,200000)};
    fs::path blocked;
    std::uint64_t bytes = 0;
    try {
        c.run_with_checked_storage([&] {
            auto it = input.open(c);
            require(it->release_memory(512) > 0, "exception fixture did not spill");
            for (const auto& file : fs::directory_iterator(roots.ssd)) {
                if (file.path().extension() == ".run") blocked = file.path();
            }
            bytes = fs::file_size(blocked);
            fs::remove(blocked);
            fs::create_directory(blocked);
            std::ofstream{blocked / "block"}.put('x');
            it->close();
            throw std::domain_error("consumer stopped");
        });
        throw std::logic_error("execution failure was swallowed");
    } catch (const std::runtime_error& e) {
        require(std::string(e.what()).find(blocked.string()) != std::string::npos, "cleanup lost the path");
        require_throws_with<std::domain_error>([&] { std::rethrow_if_nested(e); }, "consumer stopped", "cleanup lost primary error");
    }
    auto& tier = c.storage_tiers().ssd();
    require(tier.quota().live_bytes() == bytes && tier.quota().available_bytes() == 200000 - bytes, "unlink failure returned occupied capacity");
    fs::remove(blocked / "block");
    c.check_storage_cleanup();
    check_live(tier, 0);
}

}

int main() {
    return rqe::test::run_tests({
        {"initial placement, stable rows and chains", test_placement},
        {"grouped initial runs", test_grouped_runs},
        {"intermediate merges across tiers", test_intermediate_merges},
        {"grouped intermediate merges", test_grouped_merges},
        {"memory budget sweep", test_budget_sweep},
        {"pressure tails, refusal and net RAM", test_pressure},
        {"execution scope and failure cleanup", test_scope_and_failures},
        {"failed tail preparation", test_failed_tail_preparation},
        {"checked cleanup during an exception", test_cleanup_during_exception},
#if defined(__unix__) || defined(__APPLE__)
        {"operating system close failure after flush", test_writer_close_error},
#endif
    });
}
