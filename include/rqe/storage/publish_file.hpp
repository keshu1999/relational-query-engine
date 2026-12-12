#ifndef RQE_STORAGE_PUBLISH_FILE_HPP
#define RQE_STORAGE_PUBLISH_FILE_HPP

#include <filesystem>
#include <system_error>

namespace rqe {

// Gives a finished file its final name only if nothing holds that name yet, so no file, folder or link is ever replaced.
// The file ends with only that name, through a rename that refuses a taken name, or publish_by_link where no such rename exists.
// A file system with neither gets the system's error, never a weaker promise, as filesystem_error with errc::file_exists for a taken name.
// On failure the final name is absent, except for a link publish_by_link can neither keep nor withdraw, which its error names.
void publish_new_file(const std::filesystem::path& from, const std::filesystem::path& to);

// The same promise through a hard link, which refuses a taken name, and then the removal of the staged name.
// If the staged name cannot be removed, the link is withdrawn and the error thrown, so a published file never has a hidden second name.
// A link that cannot be withdrawn either is named in the error, with both causes, so the user knows where it remains.
void publish_by_link(const std::filesystem::path& from, const std::filesystem::path& to);

// Removes a file this program made, returning the error when the system refuses and nothing when it is removed or already gone.
// A file that cannot be removed is never emptied or changed, since another name, such as a backup's hard link, may share its contents.
[[nodiscard]] std::error_code discard_file(const std::filesystem::path& path) noexcept;

}

#endif
