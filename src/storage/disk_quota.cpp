#include "rqe/storage/disk_quota.hpp"

#include <algorithm>
#include <exception>
#include <limits>
#include <stdexcept>
#include <utility>

namespace rqe {

DiskQuota::DiskQuota(std::optional<std::uint64_t> limit, MemoryBudget& memory)
    : limit_(limit), memory_(memory), entries_(BudgetAllocator<Entry>{memory}) {}

std::uint64_t DiskQuota::available_bytes() const noexcept {
    return limit_.value_or(std::numeric_limits<std::uint64_t>::max()) - live_ - reserved_;
}

std::optional<DiskQuota::Reservation> DiskQuota::try_reserve(std::uint64_t bytes) {
    if (bytes > available_bytes()) {
        return std::nullopt;
    }
    const auto entry = entries_.insert(entries_.end(), Entry{bytes, {}, {}});
    reserved_ += bytes;
    peak_ = std::max(peak_, live_ + reserved_);
    return Reservation{*this, entry};
}

void DiskQuota::remove(Entries::iterator entry) {
    if (entry->file) {
        entry->file->remove();
    }
    if (entry->finished) {
        live_ -= entry->bytes;
    } else {
        reserved_ -= entry->bytes;
    }
    entries_.erase(entry);
}

void DiskQuota::retry_cleanup() {
    std::exception_ptr failure;
    for (auto it = entries_.begin(); it != entries_.end();) {
        auto entry = it++;
        if (entry->abandoned) {
            try {
                remove(entry);
            } catch (const std::filesystem::filesystem_error&) {
                if (!failure) {
                    failure = std::current_exception();
                }
            }
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

DiskQuota::Reservation::Reservation(DiskQuota& quota, Entries::iterator entry) noexcept
    : quota_(&quota), entry_(entry) {}

DiskQuota::Reservation::Reservation(Reservation&& other) noexcept
    : quota_(std::exchange(other.quota_, nullptr)), entry_(std::exchange(other.entry_, {})) {}

DiskQuota::Reservation& DiskQuota::Reservation::operator=(Reservation&& other) {
    if (this != &other) {
        remove();
        quota_ = std::exchange(other.quota_, nullptr);
        entry_ = std::exchange(other.entry_, {});
    }
    return *this;
}

DiskQuota::Reservation::~Reservation() {
    try {
        remove();
    } catch (...) {
        // Leave the node in the quota for checked cleanup without allocating during unwinding.
        entry_->abandoned = true;
    }
}

const TempRunFile& DiskQuota::Reservation::create_file(const std::filesystem::path& directory) {
    if (!quota_ || entry_->file) {
        throw std::logic_error("Disk reservation cannot create another file");
    }
    entry_->file.emplace(TempRunFile::create(directory));
    try {
        entry_->path_charge = quota_->memory_.reserve(path_charge_bytes(entry_->file->path().native().size()));
    } catch (...) {
        remove();
        throw;
    }
    return *entry_->file;
}

void DiskQuota::Reservation::finish(std::optional<std::uint64_t> expected_bytes) {
    if (!quota_ || !entry_->file || entry_->finished) {
        throw std::logic_error("Disk reservation has no unfinished file");
    }
    const auto bytes = std::filesystem::file_size(entry_->file->path());
    if (bytes > entry_->bytes) {
        throw std::length_error("Run exceeds its disk reservation");
    }
    if (expected_bytes && *expected_bytes != bytes) {
        throw std::invalid_argument("Closed run size differs from writer totals");
    }
    quota_->reserved_ -= entry_->bytes;
    quota_->live_ += bytes;
    entry_->bytes = bytes;
    entry_->finished = true;
}

void DiskQuota::Reservation::remove() {
    if (quota_) {
        quota_->remove(entry_);
        quota_ = nullptr;
        entry_ = {};
    }
}

}
