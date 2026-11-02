#ifndef RQE_STORAGE_TEMP_RUN_FILE_HPP
#define RQE_STORAGE_TEMP_RUN_FILE_HPP

#include <filesystem>

namespace rqe {

// Owns one disposable file, never a user-selected result path or its directory.
// Close all readers/writers before removing or destroying the owner.
// Paths must not be externally renamed/replaced while owned.
class TempRunFile {
public:
    // Creates an empty file exclusively in an existing directory. The returned
    // absolute path is independent of subsequent working-directory changes.
    // Empty/NUL-containing paths throw invalid_argument; filesystem failures
    // throw filesystem_error. Does not create missing parent directories.
    [[nodiscard]] static TempRunFile create(const std::filesystem::path& directory);

    TempRunFile(const TempRunFile&) = delete;
    TempRunFile& operator=(const TempRunFile&) = delete;

    TempRunFile(TempRunFile&& other) noexcept;
    // Removes the current file first; failure leaves both owners unchanged.
    TempRunFile& operator=(TempRunFile&& other);

    // Best-effort cleanup. Use remove() when deletion errors must be reported.
    ~TempRunFile() noexcept;

    // Empty after a successful remove or move from this object.
    [[nodiscard]] const std::filesystem::path& path() const noexcept;

    // Idempotent, including when the file is already absent. Non-recursive.
    // A deletion failure throws filesystem_error and preserves the owned path.
    void remove();

private:
    explicit TempRunFile(std::filesystem::path&& path) noexcept;
    std::filesystem::path path_;
};

}

#endif
