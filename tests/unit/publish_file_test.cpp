#include "rqe/storage/publish_file.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using rqe::test::require;
using rqe::test::require_throws;

void write(const fs::path& path, const std::string& text) {
    std::ofstream out{path, std::ios::binary};
    out << text;
}

std::string read(const fs::path& path) {
    std::ifstream in{path, std::ios::binary};
    std::ostringstream bytes;
    bytes << in.rdbuf();
    return bytes.str();
}

// A publication that finds the name taken, by a file, a folder, or a link, leaves both files exactly as they were.
void require_refused(void (*publish)(const fs::path&, const fs::path&), const fs::path& directory) {
    const auto staged = directory / "staged";
    write(staged, "new\n");
    write(directory / "taken.csv", "old\n");
    require_throws<fs::filesystem_error>([&] { publish(staged, directory / "taken.csv"); }, "a publication replaced a file");
    require(read(directory / "taken.csv") == "old\n" && read(staged) == "new\n", "a refused publication changed a file");
    fs::create_directories(directory / "folder.csv" / "inside");
    require_throws<fs::filesystem_error>([&] { publish(staged, directory / "folder.csv"); }, "a publication replaced a folder");
    require(fs::exists(directory / "folder.csv" / "inside"), "a refused publication changed a folder");
#if !defined(_WIN32)
    fs::create_symlink(directory / "missing", directory / "dangling.csv");
    require_throws<fs::filesystem_error>([&] { publish(staged, directory / "dangling.csv"); }, "a publication replaced a dangling link");
    require(fs::is_symlink(directory / "dangling.csv") && read(staged) == "new\n", "a refused publication changed a link");
#endif
}

// A published file has only its final name, and a taken name of any kind is refused.
void test_publish_new_file() {
    rqe::test::TemporaryDirectory directory;
    const auto staged = directory.path() / ".staged";
    write(staged, "rows\n");
    rqe::publish_new_file(staged, directory.path() / "final.csv");
    require(read(directory.path() / "final.csv") == "rows\n" && !fs::exists(staged), "a published file kept its staged name");
    require_refused(&rqe::publish_new_file, directory.path());
}

// Publishing through a link makes the same promises, and withdraws the link when the staged name cannot be removed.
void test_publish_by_link() {
    rqe::test::TemporaryDirectory directory;
    const auto staged = directory.path() / ".staged";
    write(staged, "rows\n");
    rqe::publish_by_link(staged, directory.path() / "final.csv");
    require(read(directory.path() / "final.csv") == "rows\n" && !fs::exists(staged), "a linked file kept its staged name");
    require_refused(&rqe::publish_by_link, directory.path());
#if !defined(_WIN32)
    // A folder that refuses removals keeps the staged name, which only a non-root user can be refused.
    if (geteuid() != 0) {
        const auto locked = directory.path() / "locked";
        fs::create_directory(locked);
        write(locked / "staged", "rows\n");
        fs::permissions(locked, fs::perms::owner_read | fs::perms::owner_exec);
        bool threw = false;
        try {
            rqe::publish_by_link(locked / "staged", directory.path() / "linked.csv");
        } catch (const fs::filesystem_error&) {
            threw = true;
        }
        fs::permissions(locked, fs::perms::owner_all);
        require(threw, "a link was published although its staged name could not be removed");
        require(!fs::exists(directory.path() / "linked.csv"), "a file was published with a hidden second name");
    }
#endif
}

// A discarded file is removed, and one the system refuses to remove is reported and left exactly as it is.
// Changing it could destroy another name's contents, such as a backup's hard link, so its bytes must stay.
void test_discard_file() {
    rqe::test::TemporaryDirectory directory;
    write(directory.path() / "scratch", "rows\n");
    require(!rqe::discard_file(directory.path() / "scratch") && !fs::exists(directory.path() / "scratch"), "a discarded file was not removed");
    require(!rqe::discard_file(directory.path() / "never_made") && !fs::exists(directory.path() / "never_made"),
            "discarding a missing file failed or made one");
#if !defined(_WIN32)
    if (geteuid() != 0) {
        const auto locked = directory.path() / "locked";
        fs::create_directory(locked);
        write(locked / "scratch", "rows\n");
        fs::create_hard_link(locked / "scratch", directory.path() / "backup");
        write(directory.path() / "target", "keep\n");
        fs::create_symlink(directory.path() / "target", locked / "link");
        fs::permissions(locked, fs::perms::owner_read | fs::perms::owner_exec);
        const bool file_refused = static_cast<bool>(rqe::discard_file(locked / "scratch"));
        const bool link_refused = static_cast<bool>(rqe::discard_file(locked / "link"));
        fs::permissions(locked, fs::perms::owner_all);
        require(file_refused && link_refused, "a refused removal was not reported");
        require(read(locked / "scratch") == "rows\n" && read(directory.path() / "backup") == "rows\n",
                "a file the system would not remove, or its hard-linked backup, was changed");
        require(read(directory.path() / "target") == "keep\n", "discarding a link changed its target");
    }
#endif
}

}

int main() {
    return rqe::test::run_tests({
        {"publish new file", test_publish_new_file},
        {"publish by link", test_publish_by_link},
        {"discard file", test_discard_file},
    });
}
