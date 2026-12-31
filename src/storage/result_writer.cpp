#include "rqe/storage/result_writer.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/storage/publish_file.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <stdexcept>
#include <system_error>

namespace rqe {

std::filesystem::path checked_destination(const std::filesystem::path& destination) {
    namespace fs = std::filesystem;
    if (
        destination.empty() ||
        destination.filename().empty() ||
        destination.filename() == "." ||
        destination.filename() == ".." ||
        destination.native().find(fs::path::value_type{}) != fs::path::string_type::npos
    ) {
        throw std::invalid_argument("Result destination must name a file and contain no NUL");
    }
    const auto parent = fs::canonical(destination.has_parent_path() ? destination.parent_path() : fs::path{"."});
    if (!fs::is_directory(parent)) {
        throw fs::filesystem_error("Result parent is not a directory", parent,
                                   std::make_error_code(std::errc::not_a_directory));
    }
    auto resolved = parent / destination.filename();
    if (fs::exists(fs::symlink_status(resolved))) {
        throw fs::filesystem_error("Result destination already exists", resolved,
                                   std::make_error_code(std::errc::file_exists));
    }
    return resolved;
}

RunFileInfo write_result(const Plan& plan, const std::filesystem::path& destination,
                          ExecutionContext& context, std::size_t buffer_bytes) {
    if (buffer_bytes == 0) {
        throw std::invalid_argument("Result writer requires a positive buffer size");
    }
    const auto resolved = checked_destination(destination);
    auto staging = TempRunFile::create(resolved.parent_path());
    RunWriter writer{staging, plan.schema(), context, buffer_bytes};
    auto iterator = plan.make_iterator(context);
    if (!iterator) {
        throw std::logic_error("Result child returned a null iterator");
    }
    try {
        iterator->open();
        {
            Row row;
            while (iterator->next(row)) {
                writer.append(row);
            }
        }
        iterator->close();
    } catch (...) {
        try {
            iterator->close();
        } catch (...) {
            // Preserve the original execution failure.
        }
        throw;
    }
    const auto info = writer.finish();
    // Publish atomically without replacing an existing destination, and leave the file under no other name.
    // A last check for an interrupt, so a result is never published while one is pending.
    try {
        check_interrupt();
        publish_new_file(staging.path(), resolved);
    } catch (...) {
        // The publication error is already on its way, and a staged file that stays is named nowhere else.
        (void)discard_file(staging.path());
        throw;
    }
    return info;
}

}
