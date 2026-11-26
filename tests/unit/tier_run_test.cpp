#include "rqe/storage/tier_run.hpp"
#include "rqe/grouping/group_reducer.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <fstream>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <cerrno>
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace rqe;
using namespace rqe::test;
namespace fs = std::filesystem;

struct Roots {
    TemporaryDirectory directory;
    fs::path ssd = directory.path() / "ssd";
    fs::path hdd = directory.path() / "hdd";
    Roots() {
        fs::create_directory(ssd);
        fs::create_directory(hdd);
    }
    ExecutionOptions options() const {
        ExecutionOptions opts{262144, directory.path(), 42, false};
        opts.storage_tiers = StorageTierOptions{{ssd, 4096, 7}, {hdd, 0, 13}};
        return opts;
    }
};

const Schema ints{{{"id", DataType::Int64}}};
const Row one{{Value{1}}};

TierRun write_one(StorageTier& tier, const Schema& schema, const Row& row) {
    const auto size = RunFileSize::for_rows(schema, std::span{&row, 1});
    auto writer = tier.try_write(schema, size, 256);
    require(bool(writer), "test run did not fit tier");
    writer->append(row, 3);
    return writer->finish();
}

void test_roots() {
    Roots roots;
    ExecutionContext legacy;
    legacy.check_storage_cleanup();
    require_throws<std::logic_error>([&] { (void)legacy.storage_tiers(); }, "legacy execution unexpectedly enabled tiering");
    auto opts = roots.options();
    opts.storage_tiers->ssd.directory = roots.hdd;
    ExecutionContext identical{opts};
    require_throws<std::invalid_argument>([&] { (void)identical.storage_tiers(); }, "accepted identical tier roots");
#if !defined(_WIN32)
    const auto alias = roots.directory.path() / "alias";
    fs::create_directory_symlink(roots.hdd, alias);
    opts.storage_tiers->ssd.directory = alias;
    ExecutionContext aliased{opts};
    require_throws<std::invalid_argument>([&] { (void)aliased.storage_tiers(); }, "accepted aliased tier roots");
    fs::remove(alias);
    fs::create_directory_symlink(roots.ssd, alias);
    require(aliased.storage_tiers().ssd().root() == roots.ssd, "retry did not bind the canonical root");
    fs::remove(alias);
    fs::create_directory_symlink(roots.hdd, alias);
    require(write_one(aliased.storage_tiers().ssd(), ints, one).path().parent_path() == roots.ssd, "retargeted alias redirected a bound tier");
#endif
    opts = roots.options();
    opts.storage_tiers->ssd.directory = roots.directory.path() / "missing";
    ExecutionContext missing{opts};
    missing.check_storage_cleanup();
    require_throws<fs::filesystem_error>([&] { (void)missing.storage_tiers(); }, "missing active directory was used");
    opts.storage_tiers->ssd.capacity_bytes = 0;
    ExecutionContext bypass{opts};
    require(!bypass.storage_tiers().ssd().try_write(ints, 78, 1), "disabled SSD created a run");
    require(write_one(bypass.storage_tiers().hdd(), ints, one).info().file_bytes == 78, "HDD-only execution failed");
    opts.storage_tiers->hdd.directory = std::string("a\0b", 3);
    require_throws<std::invalid_argument>([&] { ExecutionContext invalid{opts}; }, "NUL tier root passed setup");
    opts = roots.options();
    opts.storage_tiers->ssd.page_bytes = 0;
    require_throws<std::invalid_argument>([&] { ExecutionContext invalid{opts}; }, "zero page passed setup");
}

void test_ceiling_and_publication() {
    Roots roots;
    auto opts = roots.options();
    opts.storage_tiers->ssd.page_bytes = 128;
    ExecutionContext ctx{opts};
    auto& ssd = ctx.storage_tiers().ssd();
    for (std::size_t buffer : {1u, 6u, 128u}) {
        const auto writes = ssd.transfers().bytes_written;
        require_throws<std::invalid_argument>([&] { (void)ssd.try_write(ints, 38, buffer); }, "header and footer were not admitted together");
        require(ssd.transfers().bytes_written == writes && fs::is_empty(roots.ssd), "undersized envelope caused I/O");
        auto empty = ssd.try_write(ints, 39, buffer);
        require(empty->finish().info().file_bytes == 39, "exact-fit empty file failed");
        auto writer = ssd.try_write(ints, 116, buffer);
        writer->append(one);
        const auto path = fs::directory_iterator(roots.ssd)->path();
        const auto before = fs::file_size(path);
        if (buffer == 128) {
            require(before == 0, "large-buffer fixture flushed before the rejected append");
        }
        const auto transfers = ssd.transfers().bytes_written;
        require_throws<std::length_error>([&] { writer->append(one); }, "second record consumed reserved footer space");
        require(fs::file_size(path) == before && ssd.transfers().bytes_written == transfers, "rejected record wrote a partial frame");
        require_throws<std::logic_error>([&] { (void)writer->finish(); }, "published a writer after a rejected record");
        require(fs::is_empty(roots.ssd) && ssd.quota().available_bytes() == 4096, "failed publication retained file or charge");
        auto exact = ssd.try_write(ints, 117, buffer);
        exact->append(one);
        exact->append(one);
        require(exact->finish().info().file_bytes == 117, "exact two-row ceiling failed");
    }
    {
        auto pending = ssd.try_write(ints, 4096, 1);
        require(bool(pending), "whole-tier reservation failed");
        const auto before = ssd.transfers().bytes_written;
        require(!ssd.try_write(ints, 39, 1) && ssd.transfers().bytes_written == before, "quota refusal wrote a second file");
        require_throws<std::logic_error>([&] { ctx.check_storage_cleanup(); }, "checked cleanup ignored a pending writer");
        auto separate = write_one(ctx.storage_tiers().hdd(), ints, one);
        require(separate.info().file_bytes == 78 && ssd.quota().reserved_bytes() == 4096, "HDD allocation consumed SSD capacity");
    }
    auto input = write_one(ssd, ints, one);
    auto& hdd = ctx.storage_tiers().hdd();
    auto writer = hdd.try_write(ints, 256, 1);
    writer->append(one);
    const auto path = fs::directory_iterator(roots.hdd)->path();
    fs::resize_file(path, 200);
    require_throws<std::invalid_argument>([&] { (void)writer->finish(); }, "published a file whose physical size differs from writer totals");
    require_throws<std::logic_error>([&] { (void)writer->finish(); }, "retried a failed publication");
    require(hdd.quota().empty() && fs::exists(input.path()) && ssd.quota().live_bytes() == 78, "publication failure damaged the input");
    input.remove();
    ctx.check_storage_cleanup();
}

void test_finite_publication_overlap() {
    Roots roots;
    for (const std::uint64_t cap : {272u, 273u}) {
        auto opts = roots.options();
        opts.storage_tiers->ssd.capacity_bytes = cap;
        ExecutionContext ctx{opts};
        auto& tier = ctx.storage_tiers().ssd();
        auto first = write_one(tier, ints, one);
        auto second = write_one(tier, ints, one);
        const auto& q = tier.quota();
        require(q.live_bytes() == 156 && !q.reserved_bytes(), "wrong overlapping input charge");
        auto output = tier.try_write(ints, 117, 8);
        if (cap == 272) {
            require(!output && q.live_bytes() == 156 && !q.reserved_bytes(), "overbooked output beside live inputs");
        } else {
            require(output && q.live_bytes() == 156 && q.reserved_bytes() == 117, "lost reservation beside live inputs");
            output->append(one);
            output->append(one);
            auto published = output->finish();
            swap(published, first);
            require(q.live_bytes() == 273 && q.reserved_bytes() == 0 && q.peak_bytes() == cap, "publication retired an input");
            published.remove();
            require(q.live_bytes() == 195 && fs::file_size(first.path()) == 117, "retired the wrong run after publication");
        }
        second.remove();
        first.remove();
        ctx.check_storage_cleanup();
    }
}

void test_reads_and_tier_counters() {
    Roots roots;
    auto opts = roots.options();
    opts.device_bandwidth_bytes_per_second = 1e9;
    opts.storage_tiers->ssd.bandwidth_bytes_per_second = 2e9;
    opts.storage_tiers->hdd.bandwidth_bytes_per_second = 1e9;
    ExecutionContext ctx{opts};
    auto& tiers = ctx.storage_tiers();
    for (auto* tier : {&tiers.ssd(), &tiers.hdd()}) {
        auto run = write_one(*tier, ints, one);
        require(&run.tier() == tier && run.path().parent_path() == tier->root(), "run bound to wrong tier");
        const auto blocks = (78 + tier->page_bytes() - 1) / tier->page_bytes();
        require(tier->transfers().written_blocks == blocks && tier->transfers().bytes_written == 78, "tier write block totals differ from file");
        require_throws<std::invalid_argument>([&] { (void)run.open_reader(Schema{{{"id", DataType::Double}}}, 256); }, "accepted same-width wrong type");
        require_throws<std::invalid_argument>([&] { (void)TierRun::merge_size(Schema{{{"id", DataType::Int64, true}}}, std::span{&run,1}); },
                                              "accepted wrong nullability for merge");
        auto reader = run.open_reader(Schema{{{"renamed", DataType::Int64}}}, 256);
        Row row;
        std::size_t offset = 0;
        require(reader->next(row, offset) && offset == 3, "tier reader lost row or offset");
        check_row(row, one);
        require(!reader->next(row) && !reader->next(row), "duplicate EOF read");
        require(tier->device()->transfers() == 2 * blocks && ctx.device()->transfers() == 0, "tier file reached the wrong device queue");
        require(tier->transfers().read_blocks == blocks && tier->transfers().bytes_read == 78, "tier read totals differ from file");
        require_throws<std::logic_error>([&] { run.remove(); }, "file removed while reader handle pinned it");
        reader.reset();
        run.remove();
    }
    require(ctx.stats().bytes_read == 156 && ctx.stats().bytes_written == 156, "global and per-tier I/O differ");
    ctx.check_storage_cleanup();
    require(ctx.memory().used_bytes() == 0, "tier run or reader retained RAM");
}

void test_reader_pins_and_cleanup_failures() {
    Roots roots;
    ExecutionContext ctx{roots.options()};
    auto& tiers = ctx.storage_tiers();
    std::shared_ptr<RunReader> reader;
    {
        auto run = write_one(tiers.ssd(), ints, one);
        reader = run.open_reader(ints, 1);
    }
    require_throws<std::logic_error>([&] { ctx.check_storage_cleanup(); }, "cleanup ignored a pinned run");
    Row row;
    require(reader->next(row), "last run descriptor destroyed an open reader's file");
    reader.reset();
    require(fs::is_empty(roots.ssd), "last reader did not retire the run");

    fs::path blocked, retryable;
    for (auto* tier : {&tiers.ssd(), &tiers.hdd()}) {
        auto run = write_one(*tier, ints, one);
        auto path = run.path();
        fs::remove(path);
        fs::create_directory(path);
        std::ofstream{path / "keep"}.put('x');
        (tier == &tiers.ssd() ? blocked : retryable) = path;
    }
    fs::remove(retryable / "keep");
    try {
        ctx.check_storage_cleanup();
        throw std::runtime_error("checked cleanup swallowed unlink failure");
    } catch (const fs::filesystem_error& error) {
        require(error.path1() == blocked, "checked cleanup lost failing path");
    }
    require(tiers.ssd().quota().live_bytes() == 78 && tiers.hdd().quota().empty() && !fs::exists(retryable),
            "one failed tier prevented cleanup of the other");
    fs::remove(blocked / "keep");
    ctx.check_storage_cleanup();
    ctx.check_storage_cleanup();
    require(fs::is_empty(roots.ssd) && fs::is_empty(roots.hdd), "checked cleanup leaked an owned file");
}

void test_malformed_totals() {
    RunFileSize size{ints};
    for (RunFileInfo info : {RunFileInfo{0,1,40}, {1,23,77}, {1,0,55}, {1,14,69}, {1, (std::uint64_t{1} << 56), (std::uint64_t{1} << 56) + 55}}) {
        require_throws<std::invalid_argument>([&] { size.add_run(info); }, "accepted impossible run metadata");
    }
    require_throws<std::overflow_error>([&] { size.add_run({std::numeric_limits<std::uint64_t>::max(), 0, 0}); }, "row framing overflowed");
    require(size.bytes() == 39, "rejected run altered sizing accumulator");
}

// Each round writes one group in several partials, then merges them three at a time while the old files remain live.
void test_multiway_group_bounds() {
    Roots roots;
    ExecutionContext ctx{roots.options()};
    auto& tiers = ctx.storage_tiers();
    const Schema input{{{"k", DataType::Int64}, {"x", DataType::Int64, true}, {"s", DataType::String, true}}};
    GroupReducer reducer{input, SortKey{KeyColumn{0}},
                         Grouping::aggregate({Aggregate::count_rows("rows"), Aggregate::count(1, "count"), Aggregate::sum(1, "sum"),
                                              Aggregate::average(1, "avg"), Aggregate::min(2, "lo"), Aggregate::max(2, "hi")})};
    const auto& schema = reducer.intermediate_schema();
    std::mt19937 random{842};
    for (int round = 0; round < 12; ++round) {
        std::vector<TierRun> runs;
        std::int64_t count = 0, sum = 0;
        std::optional<std::string> lo, hi;
        const int n = 10 + round % 3;
        for (int i = 0; i < n; ++i) {
            Value number = Value::null(DataType::Int64);
            Value label = Value::null(DataType::String);
            if (round && random() % 3) {
                const auto x = static_cast<std::int64_t>(random() % 101) - 50;
                number = Value{x};
                ++count;
                sum += x;
            }
            if (round && random() % 4) {
                const auto length = 1 + random() % 64;
                const std::string text(length, static_cast<char>('a' + random() % 26));
                label = Value{text};
                if (!lo || text < *lo) lo = text;
                if (!hi || text > *hi) hi = text;
            }
            auto partial = reducer.initialize(Row{{Value{round}, number, label}}, ctx.memory());
            runs.push_back(write_one(i % 2 ? tiers.ssd() : tiers.hdd(), schema, partial));
        }
        while (runs.size() > 1) {
            std::vector<TierRun> next;
            for (std::size_t i = 0; i < runs.size(); i += 3) {
                const auto group = std::span{runs}.subspan(i, std::min<std::size_t>(3, runs.size() - i));
                const auto envelope = RunFileSize{schema}.bytes();
                auto physical_bound = envelope;
                for (const auto& part : group) {
                    physical_bound += fs::file_size(part.path()) - envelope;
                }
                const auto bound = TierRun::merge_size(schema, group);
                require(bound == physical_bound, "multiway bound differs from the measured input record regions");
                auto writer = tiers.hdd().try_write(schema, bound, 64);
                require(bool(writer), "multiway reservation failed");
                std::optional<Row> combined;
                for (const auto& part : group) {
                    auto reader = part.open_reader(schema, 64);
                    Row row;
                    require(reader->next(row), "empty input partial");
                    if (combined) reducer.combine(*combined, std::move(row));
                    else combined.emplace(std::move(row));
                    require(!reader->next(row), "partial has extra rows");
                }
                writer->append(*combined);
                auto merged = writer->finish();
                require(fs::file_size(merged.path()) <= bound, "multiway partial exceeded input-record bound");
                next.push_back(std::move(merged));
            }
            runs = std::move(next);
        }
        auto reader = runs.front().open_reader(schema, 64);
        Row result;
        require(reader->next(result), "missing final partial");
        auto final = reducer.finalize(std::move(result), ctx.memory());
        check_row(final, Row{{Value{round}, Value{n}, Value{count}, count ? Value{sum} : Value::null(DataType::Int64),
                              count ? Value{static_cast<double>(sum) / count} : Value::null(DataType::Double),
                              lo ? Value{*lo} : Value::null(DataType::String), hi ? Value{*hi} : Value::null(DataType::String)}});
    }
    ctx.check_storage_cleanup();
}

void test_partial_read() {
    Roots roots;
    ExecutionContext ctx{roots.options()};
    auto& tier = ctx.storage_tiers().hdd();
    auto run = write_one(tier, ints, one);
    auto reader = run.open_reader(ints, 8);
    const auto consumed = tier.transfers().bytes_read;
    fs::resize_file(run.path(), consumed + 2);
    Row row;
    require_throws<std::invalid_argument>([&] { (void)reader->next(row); }, "short read returned a partial row");
    require(tier.transfers().bytes_read == consumed + 2 && ctx.stats().bytes_read == consumed + 2, "short read lost physical bytes");
}

void test_file_growth_during_read() {
    Roots roots;
    auto opts = roots.options();
    opts.storage_tiers->hdd.bandwidth_bytes_per_second = 1e9;
    ExecutionContext ctx{opts};
    auto& tier = ctx.storage_tiers().hdd();
    auto run = write_one(tier, ints, one);
    auto reader = run.open_reader(ints, 8);
    std::ofstream{run.path(), std::ios::binary | std::ios::app}.put('x');
    Row row;
    require(reader->next(row), "missing row before the changed footer");
    require_throws<std::invalid_argument>([&] { (void)reader->next(row); }, "accepted a file that grew after open");
    const auto& io = tier.transfers();
    require(io.bytes_read == run.info().file_bytes + 1 && ctx.stats().bytes_read == io.bytes_read,
            "footer probe lost the extra byte");
    require(tier.device()->transfers() == io.written_blocks + io.read_blocks, "footer probe skipped its device queue");
}

#if defined(__unix__) || defined(__APPLE__)
void test_partial_writes() {
    for (bool at_finish : {false, true}) {
        auto child = fork();
        require(child >= 0, "cannot fork tier write test");
        if (!child) {
            int status = 0;
            try {
                Roots roots;
                auto opts = roots.options();
                opts.storage_tiers->hdd.page_bytes = 4096;
                opts.storage_tiers->hdd.bandwidth_bytes_per_second = 1e9;
                ExecutionContext ctx{opts};
                auto& tier = ctx.storage_tiers().hdd();
                auto writer = tier.try_write(ints, 1000, at_finish ? 4096 : 17);
                struct rlimit limit{};
                require(getrlimit(RLIMIT_FSIZE, &limit) == 0, "getrlimit failed");
                limit.rlim_cur = 20;
                require(std::signal(SIGXFSZ, SIG_IGN) != SIG_ERR && setrlimit(RLIMIT_FSIZE, &limit) == 0, "setrlimit failed");
                require_throws<fs::filesystem_error>([&] {
                    writer->append(one);
                    if (at_finish) (void)writer->finish();
                }, "short physical write succeeded");
                require(tier.transfers().bytes_written == 20 && ctx.stats().bytes_written == 20 &&
                        tier.transfers().written_blocks == (at_finish ? 1u : 2u), "short write lost bytes or double-counted a block");
                require(tier.device()->transfers() == tier.transfers().written_blocks, "partial write skipped its device queue");
                require_throws<std::logic_error>([&] { (void)writer->finish(); }, "failed writer published");
                writer.reset();
                ctx.check_storage_cleanup();
                require(fs::is_empty(roots.hdd), "failed tier write leaked output");
            } catch (const std::exception& e) {
                std::cerr << e.what() << '\n';
                status = 1;
            }
            _exit(status);
        }
        int status;
        pid_t waited;
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
        require(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "isolated tier write check failed");
    }
}
#endif
}

int main() {
    return rqe::test::run_tests({
        {"canonical roots and opt-in", test_roots},
        {"pre-write ceiling and publication", test_ceiling_and_publication},
        {"pinned reads, schema and per-tier transfers", test_reads_and_tier_counters},
        {"finite publication overlap", test_finite_publication_overlap},
        {"checked teardown and retry", test_reader_pins_and_cleanup_failures},
        {"malformed size metadata", test_malformed_totals},
        {"multiway grouped file bounds", test_multiway_group_bounds},
        {"partial physical read", test_partial_read},
        {"file growth during read", test_file_growth_during_read},
#if defined(__unix__) || defined(__APPLE__)
        {"partial physical writes", test_partial_writes},
#endif
    });
}
