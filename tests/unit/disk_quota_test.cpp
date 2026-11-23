#include "rqe/storage/disk_quota.hpp"
#include "rqe/storage/row_codec.hpp"
#include "rqe/storage/run_file.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <utility>

namespace {
using namespace rqe;
using rqe::test::TemporaryDirectory;
using rqe::test::require;
using rqe::test::require_throws;
namespace fs = std::filesystem;

void test_limits_and_reservation_rollback() {
    MemoryBudget memory{65536};
    DiskQuota disabled{0, memory};
    require(!disabled.try_reserve(1) && disabled.try_reserve(0), "zero-capacity tier accepted nonempty output or rejected zero");
    DiskQuota finite{99, memory};
    {
        auto first = finite.try_reserve(60);
        require(first && !finite.try_reserve(40), "one-byte overflow was accepted");
        require(finite.reserved_bytes() == 60 && finite.peak_bytes() == 60, "failed request altered counters");
        auto second = finite.try_reserve(39);
        require(second && finite.available_bytes() == 0 && finite.peak_bytes() == 99, "exact-fit reservations were miscounted");
        auto moved = std::move(*first);
        first.reset();
        require(finite.reserved_bytes() == 99, "moved-from handle returned disk bytes");
        moved.remove();
        moved.remove();
        require(finite.available_bytes() == 60, "removing a reservation twice changed occupancy");
    }
    require(finite.reserved_bytes() == 0 && finite.live_bytes() == 0 && finite.peak_bytes() == 99, "rollback lost accounting history");

    DiskQuota unlimited{std::nullopt, memory};
    auto largest = unlimited.try_reserve(std::numeric_limits<std::uint64_t>::max());
    require(largest && !unlimited.try_reserve(1) && unlimited.available_bytes() == 0, "unlimited quota counter wrapped");
    largest.reset();
    auto occupied = memory.reserve(memory.remaining_bytes());
    require_throws<std::bad_alloc>([&] { (void)finite.try_reserve(1); }, "ledger node bypassed the RAM budget");
    require(finite.reserved_bytes() == 0 && finite.available_bytes() == 99, "failed ledger allocation charged disk");
}

void test_finish_and_replacement() {
    TemporaryDirectory directory;
    MemoryBudget memory{65536};
    DiskQuota quota{100, memory};
    auto first = quota.try_reserve(80).value();
    require_throws<std::logic_error>([&] { first.finish(); }, "published a reservation without a file");
    const auto path = first.create_file(directory.path()).path();
    fs::resize_file(path, 60);
    first.finish();
    require(quota.reserved_bytes() == 0 && quota.live_bytes() == 60 && quota.available_bytes() == 40,
            "finishing did not shrink the reservation to actual bytes");
    require_throws<std::logic_error>([&] { first.finish(); }, "published the same file twice");
    require(!quota.try_reserve(41), "live input was reclaimed before output creation");
    auto output = quota.try_reserve(40).value();
    const auto replacement = output.create_file(directory.path()).path();
    fs::resize_file(replacement, 40);
    output.finish();
    require(quota.live_bytes() == 100 && quota.peak_bytes() == 100, "output did not coexist with live input");
    first = std::move(output);
    require(!fs::exists(path) && fs::file_size(replacement) == 40 && quota.live_bytes() == 40,
            "replacement failed to transfer ownership or delete its old file");
    fs::remove(replacement);
    first.remove();
    require(quota.available_bytes() == 100 && memory.used_bytes() == 0, "confirmed absence retained a charge");
}

void test_publish_across_two_quotas() {
    TemporaryDirectory directory;
    MemoryBudget memory{65536};
    DiskQuota ssd{60, memory};
    DiskQuota hdd{80, memory};
    auto slot = ssd.try_reserve(60).value();
    auto output = hdd.try_reserve(80).value();
    const auto input_path = slot.create_file(directory.path()).path();
    const auto output_path = output.create_file(directory.path()).path();
    fs::resize_file(input_path, 60);
    fs::resize_file(output_path, 80);
    slot.finish();
    output.finish();

    static_assert(noexcept(swap(slot, output)));
    swap(slot, output);
    require(ssd.live_bytes() == 60 && hdd.live_bytes() == 80 && fs::exists(input_path) && fs::exists(output_path),
            "publishing an output retired an input before the exchange completed");
    output.remove();
    require(ssd.available_bytes() == 60 && hdd.available_bytes() == 0 && !fs::exists(input_path) && fs::exists(output_path),
            "retiring displaced input released the published output or the wrong quota");
    slot.remove();
    require(hdd.available_bytes() == 80 && fs::is_empty(directory.path()), "published output leak");
}

void test_finished_run_at_three_capacities() {
    TemporaryDirectory directory;
    const Schema schema{{{"key", DataType::String}}};
    const Row row{{Value{std::string(513, 'x')}}};
    RunFileSize size{schema};
    size.add_record(RowCodec::encoded_size(row, schema));
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    for (const auto capacity : {size.bytes() - 1, size.bytes(), size.bytes() + 1}) {
        DiskQuota quota{capacity, context.memory()};
        auto reservation = quota.try_reserve(size.bytes());
        if (capacity < size.bytes()) {
            require(!reservation && quota.peak_bytes() == 0 && fs::is_empty(directory.path()),
                    "one-byte-short quota admitted a file or changed peak usage");
            continue;
        }
        require(reservation.has_value(), "refused a run that fits");
        const auto& file = reservation->create_file(directory.path());
        RunFileInfo info;
        {
            RunWriter writer{file, schema, context, 17};
            writer.append(row);
            info = writer.finish();
        }
        reservation->finish();
        require(quota.live_bytes() == size.bytes() && info.file_bytes == quota.live_bytes() &&
                fs::file_size(file.path()) == info.file_bytes, "quota, wire prediction and physical file differ");
        reservation->remove();
        require(quota.available_bytes() == capacity && fs::is_empty(directory.path()), "closed run retained quota or file");
    }
}

void test_failed_output() {
    TemporaryDirectory directory;
    MemoryBudget memory{65536};
    DiskQuota quota{64, memory};
    {
        auto reservation = quota.try_reserve(64).value();
        require_throws<fs::filesystem_error>([&] { (void)reservation.create_file(directory.path() / "missing"); },
                                             "created run in missing directory");
        const auto path = reservation.create_file(directory.path()).path();
        fs::resize_file(path, 65);
        require_throws<std::length_error>([&] { reservation.finish(); }, "accepted more bytes than reserved");
        require(quota.reserved_bytes() == 64 && quota.live_bytes() == 0, "failed finish changed reservation");
    }
    require(quota.available_bytes() == 64 && fs::is_empty(directory.path()), "partial output survived rollback");
    auto reservation = quota.try_reserve(64).value();
    auto occupied = memory.reserve(memory.remaining_bytes());
    require_throws<std::bad_alloc>([&] { (void)reservation.create_file(directory.path()); }, "run path bypassed RAM budget");
    require(fs::is_empty(directory.path()) && quota.available_bytes() == 64, "failed path charge left a file or disk charge");
}

// Substitute a nonempty directory for the file to force unlink failure even under a privileged test runner.
void test_failed_removal(bool finished) {
    TemporaryDirectory directory;
    MemoryBudget memory{65536};
    DiskQuota quota{100, memory};
    auto first = quota.try_reserve(90).value();
    auto other = quota.try_reserve(10).value();
    fs::path path;
    {
        auto run = std::move(first);
        path = run.create_file(directory.path()).path();
        fs::resize_file(path, 90);
        if (finished) {
            run.finish();
        }
        fs::remove(path);
        fs::create_directory(path);
        std::ofstream{path / "sentinel"}.put('x');
        require_throws<fs::filesystem_error>([&] { run = std::move(other); }, "move assignment released an undeletable destination");
        require_throws<fs::filesystem_error>([&] { run.remove(); }, "deletion error went unreported");
        require(quota.available_bytes() == 0 && quota.live_bytes() == (finished ? 90u : 0u), "unlink error changed charges");
    }
    require(!quota.try_reserve(1), "descriptor destruction released an undeletable file");
    // Leave a second abandoned file removable so the first failure cannot prevent reclaiming its bytes.
    const auto second_path = other.create_file(directory.path()).path();
    {
        auto second = std::move(other);
        fs::remove(second_path);
        fs::create_directory(second_path);
        std::ofstream{second_path / "sentinel"}.put('x');
    }
    fs::remove(second_path / "sentinel");
    try {
        quota.retry_cleanup();
        throw std::runtime_error("retry silently ignored failed deletion");
    } catch (const fs::filesystem_error& e) {
        require(e.path1() == path, "cleanup error omitted the unreclaimed path");
    }
    require(!fs::exists(second_path) && quota.available_bytes() == 10, "first failed unlink prevented a later cleanup");
    fs::remove(path / "sentinel");
    quota.retry_cleanup();
    require(!fs::exists(path) && quota.live_bytes() == 0 && quota.reserved_bytes() == 0, "retry released the wrong reservation");
    require(memory.used_bytes() == 0, "cleanup retained path or ledger memory");
}
}

int main() {
    return rqe::test::run_tests({
        {"capacity limits, moves and rollback", test_limits_and_reservation_rollback},
        {"file size, overlap and replacement", test_finish_and_replacement},
        {"publish before retiring input", test_publish_across_two_quotas},
        {"real file at S-1, S and S+1", test_finished_run_at_three_capacities},
        {"failed output rollback", test_failed_output},
        {"unfinished file survives unlink failure", [] { test_failed_removal(false); }},
        {"finished file survives unlink failure", [] { test_failed_removal(true); }},
    });
}
