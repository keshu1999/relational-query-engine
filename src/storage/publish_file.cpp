#include "rqe/storage/publish_file.hpp"

#include <cerrno>
#include <cstdio>
#include <system_error>

#if !defined(_WIN32)
#include <fcntl.h>
#endif

namespace rqe {

namespace fs = std::filesystem;

namespace {

// Renames only if nothing holds the new name, in one step, where the system offers such a rename.
// Returns the system's error, or operation_not_supported where no such rename exists.
std::error_code rename_without_replacing(const fs::path& from, const fs::path& to) noexcept {
#if defined(__APPLE__) && defined(RENAME_EXCL)
    if (::renamex_np(from.c_str(), to.c_str(), RENAME_EXCL) == 0) {
        return {};
    }
    return {errno, std::generic_category()};
#elif defined(__linux__) && defined(RENAME_NOREPLACE)
    if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) {
        return {};
    }
    return {errno, std::generic_category()};
#else
    (void)from;
    (void)to;
    return std::make_error_code(std::errc::operation_not_supported);
#endif
}

// Whether a failed rename means only that this file system cannot refuse a taken name in one step.
bool unsupported(const std::error_code& error) noexcept {
    return error == std::errc::operation_not_supported || error == std::errc::not_supported ||
           error == std::errc::function_not_supported || error == std::errc::invalid_argument;
}

[[noreturn]] void taken(const fs::path& to) {
    throw fs::filesystem_error("cannot publish without replacing what is there", to, std::make_error_code(std::errc::file_exists));
}

}

void publish_new_file(const fs::path& from, const fs::path& to) {
    const std::error_code error = rename_without_replacing(from, to);
    if (!error) {
        return;
    }
    if (error == std::errc::file_exists) {
        taken(to);
    }
    if (!unsupported(error)) {
        throw fs::filesystem_error("cannot publish", from, to, error);
    }
    publish_by_link(from, to);
}

void publish_by_link(const fs::path& from, const fs::path& to) {
    std::error_code error;
    fs::create_hard_link(from, to, error);
    if (error == std::errc::file_exists) {
        taken(to);
    }
    if (error) {
        throw fs::filesystem_error("cannot publish without replacing what is there", from, to, error);
    }
    // Two names now share the file, so the staged name must go before the file counts as published.
    std::error_code removal;
    fs::remove(from, removal);
    if (!removal) {
        return;
    }
    if (const std::error_code withdrawal = discard_file(to)) {
        throw fs::filesystem_error("cannot remove the staged name " + from.string() + " (" + removal.message() +
                                       "), nor withdraw the published name",
                                   to, withdrawal);
    }
    throw fs::filesystem_error("cannot remove the staged name of a file being published", from, removal);
}

std::error_code discard_file(const fs::path& path) noexcept {
    std::error_code error;
    if (fs::remove(path, error) || !error || error == std::errc::no_such_file_or_directory) {
        return {};
    }
    return error;
}

}
