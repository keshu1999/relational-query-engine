#ifndef RQE_STORAGE_TEMP_RUN_FILE_HPP
#define RQE_STORAGE_TEMP_RUN_FILE_HPP

#include <cstddef>
#include <filesystem>

namespace rqe {

// Run files one operator may hold open at once: a quarter of the process's open-file limit after a reserve, so operators running side by side still fit.
// It reads the limit on each call, since a program may change it between executions.
[[nodiscard]] std::size_t open_run_file_limit();

// A run file's path string lives outside the budgeted allocators, so operators charge it separately at this size.
[[nodiscard]] std::size_t path_charge_bytes(std::size_t path_length) noexcept;

// The length of a directory's resolved path, under which run files are created, so a short symlink never makes their paths look cheaper.
// A directory that cannot be resolved is estimated as given, since an operator that never spills needs no directory at all.
[[nodiscard]] std::size_t resolved_directory_length(const std::filesystem::path& directory);

// Owns one disposable file, never a user-selected result path or its directory.
// Close all readers/writers before removing or destroying the owner.
// Paths must not be externally renamed/replaced while owned.
class TempRunFile {
public:
    // Creates an empty file exclusively in an existing directory, without creating missing parents.
    // The returned absolute path is independent of subsequent working-directory changes.
    // Empty or NUL-containing paths throw invalid_argument, and filesystem failures throw filesystem_error.
    [[nodiscard]] static TempRunFile create(const std::filesystem::path& directory);

    TempRunFile(const TempRunFile&) = delete;
    TempRunFile& operator=(const TempRunFile&) = delete;

    TempRunFile(TempRunFile&& other) noexcept;
    // Removes the current file first, and a failure leaves both owners unchanged.
    TempRunFile& operator=(TempRunFile&& other);

    // Best-effort cleanup.
    // Use remove() when deletion errors must be reported.
    ~TempRunFile() noexcept;

    // Empty after a successful remove or move from this object.
    [[nodiscard]] const std::filesystem::path& path() const noexcept;

    // Idempotent even when the file is already absent, and never recursive.
    // A deletion failure throws filesystem_error and preserves the owned path.
    void remove();
    // Stops owning the file without removing it and returns its path, or an empty path when nothing is owned.
    // A caller whose last removal attempt failed uses it, so no later retry removes a file the caller has reported as left.
    [[nodiscard]] std::filesystem::path release() noexcept;

private:
    explicit TempRunFile(std::filesystem::path&& path) noexcept;
    std::filesystem::path path_;
};

}

#endif
