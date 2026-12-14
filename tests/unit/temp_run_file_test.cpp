#include "rqe/storage/temp_run_file.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;
using rqe::TempRunFile;
using rqe::test::TemporaryDirectory;
using rqe::test::require;
using rqe::test::require_throws;

static_assert(!std::is_copy_constructible_v<TempRunFile>);
static_assert(!std::is_copy_assignable_v<TempRunFile>);
static_assert(std::is_nothrow_move_constructible_v<TempRunFile>);
static_assert(std::is_move_assignable_v<TempRunFile>);
static_assert(!std::is_nothrow_move_assignable_v<TempRunFile>);
static_assert(std::is_nothrow_destructible_v<TempRunFile>);

void write_text(const fs::path& path, const std::string& text) {
    std::ofstream stream;
    stream.exceptions(std::ios::badbit | std::ios::failbit);
    stream.open(path, std::ios::binary | std::ios::trunc);
    stream << text;
    stream.close();
}

std::string read_text(const fs::path& path) {
    std::ifstream stream{path, std::ios::binary};
    require(stream.is_open(), "could not read fixture file");
    return {std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
}

void test_create_write_and_scope_cleanup() {
    TemporaryDirectory directory;
    const auto user_file = directory.path() / "result.bin";
    write_text(user_file, "keep user output");
    fs::path owned_path;
    {
        rqe::ExecutionContext context{rqe::ExecutionOptions{65536, directory.path(), 42, false}};
        auto run = TempRunFile::create(context.options().temporary_directory);
        owned_path = run.path();
        require(owned_path.is_absolute(), "run path is not absolute");
        require(owned_path.parent_path() == directory.path(), "run created outside requested directory");
        require(fs::is_regular_file(owned_path) && fs::file_size(owned_path) == 0,
                "factory did not create an empty regular file");
        write_text(owned_path, "temporary run payload");
        require(read_text(owned_path) == "temporary run payload", "run could not be reopened for I/O");
    }
    require(!fs::exists(owned_path), "destructor did not remove run");
    require(fs::is_directory(directory.path()), "run cleanup removed parent directory");
    require(read_text(user_file) == "keep user output", "cleanup changed user result file");
}

void test_unique_runs_and_vector_relocation() {
    TemporaryDirectory directory;
    std::set<fs::path> paths;
    {
        std::vector<TempRunFile> runs;
        for (int i = 0; i < 64; i++) {
            auto run = TempRunFile::create(directory.path());
            require(paths.insert(run.path()).second, "duplicate temporary path");
            write_text(run.path(), std::to_string(i));
            runs.push_back(std::move(run));
            require(run.path().empty(), "move left source ownership active");
        }
        for (int i = 0; i < 64; i++) {
            require(read_text(runs[i].path()) == std::to_string(i), "creation/move overwrote another run");
        }
    }
    for (const auto& path : paths) {
        require(!fs::exists(path), "vector destruction left a run behind");
    }
    require(fs::is_empty(directory.path()), "unique-run test leaked files");
}

void test_move_constructor_transfers_ownership() {
    TemporaryDirectory directory;
    std::optional<TempRunFile> destination;
    fs::path path;
    {
        auto source = TempRunFile::create(directory.path());
        path = source.path();
        destination.emplace(std::move(source));
        require(source.path().empty(), "moved-from path is not empty");
        source.remove();
    }
    require(fs::exists(path), "moved-from destructor removed destination file");
    destination.reset();
    require(!fs::exists(path), "destination destructor did not remove file");
}

void test_move_assignment_and_self_move() {
    TemporaryDirectory directory;
    auto destination = TempRunFile::create(directory.path());
    auto source = TempRunFile::create(directory.path());
    const auto old_path = destination.path();
    const auto new_path = source.path();
    destination = std::move(source);
    require(!fs::exists(old_path), "move assignment leaked previous destination file");
    require(destination.path() == new_path && fs::exists(new_path), "move assignment lost source file");
    require(source.path().empty(), "move assignment did not clear source");
    auto* same = &destination;
    destination = std::move(*same);
    require(destination.path() == new_path && fs::exists(new_path), "self-move removed owned file");
    destination.remove();
    auto replacement = TempRunFile::create(directory.path());
    const auto replacement_path = replacement.path();
    destination = std::move(replacement);
    require(destination.path() == replacement_path, "assignment to empty owner failed");
}

// Releasing ownership leaves the file in place and empties the owner, so nothing removes the file later.
void test_release_keeps_the_file() {
    TemporaryDirectory directory;
    fs::path path;
    {
        auto run = TempRunFile::create(directory.path());
        write_text(run.path(), "kept");
        path = run.release();
        require(run.path().empty(), "release did not empty the owner");
        require(run.release().empty(), "a second release returned a path");
    }
    require(read_text(path) == "kept", "a released file was removed or changed");
}

void test_remove_idempotence_and_absent_file() {
    TemporaryDirectory directory;
    fs::path path;
    {
        auto run = TempRunFile::create(directory.path());
        path = run.path();
        run.remove();
        require(run.path().empty() && !fs::exists(path), "remove did not release path");
        run.remove();
        write_text(path, "new unrelated file");
    }
    require(read_text(path) == "new unrelated file", "released owner removed replacement file");
    auto absent = TempRunFile::create(directory.path());
    fs::remove(absent.path());
    absent.remove();
    require(absent.path().empty(), "already-absent file did not release ownership");
    absent.remove();
}

void test_exception_and_early_return_cleanup() {
    TemporaryDirectory directory;
    fs::path failed_path;
    require_throws<std::runtime_error>([&] {
        auto run = TempRunFile::create(directory.path());
        failed_path = run.path();
        write_text(run.path(), "partial run");
        throw std::runtime_error("simulated operator failure");
    }, "simulated failure was lost");
    require(!fs::exists(failed_path), "exception unwinding leaked partial run");
    const auto early_path = [&] {
        auto run = TempRunFile::create(directory.path());
        return fs::path{run.path()};
    }();
    require(!fs::exists(early_path), "early return leaked temporary run");
}

class WorkingDirectoryGuard {
public:
    WorkingDirectoryGuard() : original_(fs::current_path()) {}
    ~WorkingDirectoryGuard() {
        fs::current_path(original_);
    }
private:
    fs::path original_;
};

void test_relative_directory_survives_cwd_change() {
    TemporaryDirectory directory;
    WorkingDirectoryGuard restore;
    fs::create_directory(directory.path() / "other");
    fs::current_path(directory.path());
    fs::path path;
    {
        auto run = TempRunFile::create(".");
        path = run.path();
        fs::current_path(directory.path() / "other");
        require(fs::exists(path), "changing cwd lost run path");
    }
    require(!fs::exists(path), "cleanup resolved run against new working directory");
}

void test_invalid_directories_preserve_existing_files() {
    TemporaryDirectory directory;
    require_throws<std::invalid_argument>([] { (void)TempRunFile::create({}); }, "empty directory accepted");
    auto bad_native = directory.path().native();
    bad_native.push_back(fs::path::value_type{});
    bad_native += fs::path{"ignored"}.native();
    require_throws<std::invalid_argument>([&] { (void)TempRunFile::create(fs::path{bad_native}); },
                                          "NUL-containing directory accepted");
    require_throws<fs::filesystem_error>([&] { (void)TempRunFile::create(directory.path() / "missing"); },
                                        "missing directory was silently created");
    const auto existing = directory.path() / "existing.run";
    write_text(existing, "preserve existing content");
    require_throws<fs::filesystem_error>([&] { (void)TempRunFile::create(existing); },
                                        "regular file accepted as directory");
    require(read_text(existing) == "preserve existing content", "failed creation changed existing file");
    require(!fs::exists(directory.path() / "missing"), "factory created a missing directory");
}

void obstruct_removal(const fs::path& path) {
    // Deterministic failure injection, independent of permission/root behavior.
    // External path replacement is outside the production owner contract.
    fs::remove(path);
    fs::create_directory(path);
    write_text(path / "keep", "obstruction");
}

void restore_file(const fs::path& path) {
    fs::remove(path / "keep");
    fs::remove(path);
    write_text(path, "restored run");
}

void test_removal_failure_preserves_owner_for_retry() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    const auto path = run.path();
    obstruct_removal(path);
    require_throws<fs::filesystem_error>([&] { run.remove(); }, "nonempty directory was removed recursively");
    require(run.path() == path, "failed removal abandoned ownership");
    require(read_text(path / "keep") == "obstruction", "failed removal changed unrelated contents");
    restore_file(path);
    run.remove();
    require(run.path().empty() && !fs::exists(path), "removal could not retry after failure");
}

void test_move_assignment_failure_preserves_both_owners() {
    TemporaryDirectory directory;
    auto destination = TempRunFile::create(directory.path());
    auto source = TempRunFile::create(directory.path());
    const auto old_path = destination.path();
    const auto new_path = source.path();
    obstruct_removal(old_path);
    require_throws<fs::filesystem_error>([&] { destination = std::move(source); },
                                        "move assignment ignored cleanup failure");
    require(destination.path() == old_path && source.path() == new_path,
            "failed move assignment changed ownership");
    require(fs::exists(new_path) && fs::exists(old_path / "keep"), "failed move removed a live file");
    restore_file(old_path);
    destination = std::move(source);
    require(!fs::exists(old_path) && destination.path() == new_path && source.path().empty(),
            "move assignment retry failed");
}

void test_destructor_cleanup_failure_does_not_throw() {
    TemporaryDirectory directory;
    fs::path path;
    {
        auto run = TempRunFile::create(directory.path());
        path = run.path();
        obstruct_removal(path);
    }
    require(read_text(path / "keep") == "obstruction", "destructor recursively removed obstruction");
    // The test fixture cleans up the obstruction, because the owner cannot guarantee deletion on OS failure.
}

}

int main() {
    return rqe::test::run_tests({
        {"create/write and scope cleanup", test_create_write_and_scope_cleanup},
        {"unique runs and vector relocation", test_unique_runs_and_vector_relocation},
        {"move construction transfers ownership", test_move_constructor_transfers_ownership},
        {"move assignment and self move", test_move_assignment_and_self_move},
        {"idempotent removal and absent file", test_remove_idempotence_and_absent_file},
        {"release keeps the file", test_release_keeps_the_file},
        {"exception and early return cleanup", test_exception_and_early_return_cleanup},
        {"relative directory and cwd change", test_relative_directory_survives_cwd_change},
        {"invalid directories preserve existing files", test_invalid_directories_preserve_existing_files},
        {"removal failure and retry", test_removal_failure_preserves_owner_for_retry},
        {"failed move preserves both owners", test_move_assignment_failure_preserves_both_owners},
        {"destructor cleanup failure", test_destructor_cleanup_failure_does_not_throw},
    });
}
