#include "rqe/storage/tier_run.hpp"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace rqe {

namespace {

std::filesystem::path resolve_directory(const std::filesystem::path& path) {
    auto result = std::filesystem::canonical(path);
    if (!std::filesystem::is_directory(result)) {
        throw std::filesystem::filesystem_error("Storage tier requires a directory", result,
                                                std::make_error_code(std::errc::not_a_directory));
    }
    return result;
}

struct WireColumn {
    DataType type;
    bool nullable;
};

}

struct TierRunState {
    TierRunState(StorageTier& tier, DiskQuota::Reservation reservation, const Schema& schema, MemoryBudget& memory)
        : tier(tier), reservation(std::move(reservation)), file(this->reservation.create_file(tier.root())),
          layout(BudgetAllocator<WireColumn>{memory}) {
        if (file.path().parent_path() != tier.root()) {
            throw std::runtime_error("Storage tier directory changed before file creation");
        }
        layout.reserve(schema.column_count());
        for (std::size_t i = 0; i < schema.column_count(); ++i) {
            const auto& column = schema.column(i);
            layout.push_back({column.type, column.nullable});
        }
    }

    void check_schema(const Schema& schema) const {
        if (schema.column_count() != layout.size()) {
            throw std::invalid_argument("Tier run column count mismatch");
        }
        for (std::size_t i = 0; i < layout.size(); ++i) {
            const auto& column = schema.column(i);
            if (column.type != layout[i].type || column.nullable != layout[i].nullable) {
                throw std::invalid_argument("Tier run wire schema mismatch");
            }
        }
    }

    StorageTier& tier;
    DiskQuota::Reservation reservation;
    const TempRunFile& file;
    std::vector<WireColumn, BudgetAllocator<WireColumn>> layout;
    RunFileInfo info;
};

struct TierRunReader {
    TierRunReader(std::shared_ptr<TierRunState> state, const Schema& schema, std::size_t buffer)
        : state(std::move(state)), reader(this->state->file.path(), schema, this->state->tier.io_, buffer) {
        if (reader.info().file_bytes != this->state->info.file_bytes) {
            throw std::invalid_argument("Tier run size changed since publication");
        }
    }
    std::shared_ptr<TierRunState> state;
    RunReader reader;
};

TierRun::TierRun(std::shared_ptr<TierRunState> state) noexcept : state_(std::move(state)) {}

TierRun& TierRun::operator=(TierRun&& other) {
    if (this != &other) {
        remove();
        state_ = std::move(other.state_);
    }
    return *this;
}

const TierRunState& TierRun::state() const {
    if (!state_) {
        throw std::logic_error("Tier run has no file");
    }
    return *state_;
}

const RunFileInfo& TierRun::info() const { return state().info; }
const StorageTier& TierRun::tier() const { return state().tier; }
const std::filesystem::path& TierRun::path() const { return state().file.path(); }

std::shared_ptr<RunReader> TierRun::open_reader(const Schema& schema, std::size_t buffer_bytes) const {
    const auto& run = state();
    run.check_schema(schema);
    auto pin = std::allocate_shared<TierRunReader>(BudgetAllocator<TierRunReader>{run.tier.io_.context.memory()},
                                                  state_, schema, std::min(buffer_bytes, run.tier.page_bytes()));
    auto* reader = &pin->reader;
    return {std::move(pin), reader};
}

std::uint64_t TierRun::merge_size(const Schema& schema, std::span<const TierRun> inputs) {
    RunFileSize size{schema};
    for (const auto& input : inputs) {
        input.state().check_schema(schema);
        size.add_run(input.info());
    }
    return size.bytes();
}

void TierRun::remove() {
    if (state_) {
        if (state_.use_count() != 1) {
            throw std::logic_error("Tier run still has readers");
        }
        state_->reservation.remove();
        state_.reset();
    }
}

TierRunWriter::TierRunWriter(std::shared_ptr<TierRunState> state, const Schema& schema, std::uint64_t ceiling, std::size_t buffer)
    : state_(std::move(state)), size_(schema), ceiling_(ceiling),
      bookkeeping_(state_->tier.io_.context.memory().reserve(sizeof(TierRunWriter) + allocation_slack_bytes)),
      writer_(state_->file, schema, state_->tier.io_, buffer) {}

void TierRunWriter::append(const Row& row, std::size_t offset) {
    if (!state_) {
        throw std::logic_error("Tier writer is no longer writable");
    }
    writer_.append_checked(row, offset, &size_, ceiling_);
}

TierRun TierRunWriter::finish() {
    if (!state_) {
        throw std::logic_error("Tier writer is no longer publishable");
    }
    auto output = std::move(state_);
    output->info = writer_.finish();
    size_.validate_totals(output->info);
    if (size_.bytes() != output->info.file_bytes) {
        throw std::logic_error("Tier writer and v2 sizing disagree");
    }
    output->reservation.finish(output->info.file_bytes);
    return TierRun{std::move(output)};
}

StorageTier::StorageTier(ExecutionContext& context, const TierOptions& options, bool unlimited)
    : root_(options.directory), page_bytes_(options.page_bytes),
      quota_(unlimited ? std::nullopt : std::optional{options.capacity_bytes}, context.memory()),
      device_(options.latency_seconds || options.bandwidth_bytes_per_second
              ? std::make_unique<ModeledDevice>(options.latency_seconds, options.bandwidth_bytes_per_second) : nullptr),
      io_{context, device_.get(), &transfers_} {
    if (root_.empty() || root_.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos || !page_bytes_) {
        throw std::invalid_argument("Storage tiers need a nonempty directory without NUL and a positive page size");
    }
}

std::size_t StorageTier::retained_bytes(const Schema& schema, std::size_t path_length) noexcept {
    // The shared allocation includes its control block and allocator, and the wire layout has a separate allocation.
    return DiskQuota::entry_memory_bound() + path_charge_bytes(path_length) + sizeof(TierRunState) +
           schema.column_count() * sizeof(WireColumn) + 3 * allocation_slack_bytes;
}

std::size_t StorageTier::writer_bytes(const Schema& schema, std::size_t path_length) noexcept {
    return retained_bytes(schema, path_length) + sizeof(TierRunWriter) + allocation_slack_bytes +
           RunWriter::metadata_bytes(schema, path_length);
}

std::size_t StorageTier::reader_pin_bytes() noexcept {
    return sizeof(TierRunReader) + 2 * allocation_slack_bytes;
}

std::unique_ptr<TierRunWriter> StorageTier::try_write(const Schema& schema, std::uint64_t ceiling, std::size_t buffer_bytes) {
    if (!buffer_bytes || ceiling < RunFileSize{schema}.bytes()) {
        throw std::invalid_argument("Tier writer requires a buffer and space for its header and footer");
    }
    auto reservation = quota_.try_reserve(ceiling);
    if (!reservation) {
        return nullptr;
    }
    auto& memory = io_.context.memory();
    auto state = std::allocate_shared<TierRunState>(BudgetAllocator<TierRunState>{memory}, *this, std::move(*reservation), schema, memory);
    return std::unique_ptr<TierRunWriter>(new TierRunWriter(std::move(state), schema, ceiling, std::min(buffer_bytes, page_bytes_)));
}

StorageTiers::StorageTiers(ExecutionContext& context, const StorageTierOptions& options)
    : ssd_(context, options.ssd, false), hdd_(context, options.hdd, options.hdd.capacity_bytes == 0),
      ssd_enabled_(options.ssd.capacity_bytes != 0) {}

void StorageTiers::resolve_roots() {
    if (resolved_) {
        return;
    }
    auto hdd = resolve_directory(hdd_.root_);
    if (ssd_enabled_) {
        auto ssd = resolve_directory(ssd_.root_);
        if (std::filesystem::equivalent(ssd, hdd)) {
            throw std::invalid_argument("SSD and HDD directories resolve to the same root");
        }
        ssd_.root_.swap(ssd);
    }
    hdd_.root_.swap(hdd);
    resolved_ = true;
}

void StorageTiers::check_cleanup() {
    std::exception_ptr failure;
    for (auto* tier : {&ssd_, &hdd_}) {
        try {
            tier->quota_.retry_cleanup();
        } catch (const std::filesystem::filesystem_error&) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (!ssd_.quota_.empty() || !hdd_.quota_.empty()) {
        throw std::logic_error("Storage tier still has live writers, runs or readers");
    }
}

}
