#ifndef RQE_STORAGE_INTERRUPTIBLE_IO_HPP
#define RQE_STORAGE_INTERRUPTIBLE_IO_HPP

#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <streambuf>
#include <vector>

// Reading or writing a pipe, a socket or a terminal can wait on another process without end.
// These functions stop waiting once a signal requests an interrupt, so a stalled peer cannot keep interrupted work running.
// They change neither the descriptor's flags nor a terminal's settings, which the process may share with its parent.
// Ordinary files never wait that way, so they are read and written as before, and so is everything on Windows.
namespace rqe {

// Opens a file for reading as std::fopen does, except that a named pipe without a writer opens at once and its first read waits instead.
// Returns null with errno set when the file cannot be opened.
[[nodiscard]] std::FILE* open_for_reading(const std::filesystem::path& path) noexcept;

// Whether reading or writing the open file can wait on another process, as for a pipe, a socket or a terminal.
[[nodiscard]] bool can_wait(std::FILE* file) noexcept;

// Whether reading an open file can wait on another process, and whether the end of such a file has been read.
// The end is kept once read, as a C stream keeps it, since on macOS waiting on a named pipe whose writer left waits for a new writer.
struct ReadState {
    bool waits = false;
    bool ended = false;
};

// Reads until data is full or the file ends, as std::fread does, and returns the count, which is short only at the end or on a failure.
// A failure, of a wait too, sets error to its errno, and a success sets it to 0.
// For a file that can wait, a pending interrupt throws Interrupted, and one that comes while the read is blocked ends the read first.
std::size_t read_file(std::FILE* file, ReadState& state, char* data, std::size_t size, int& error);

#if !defined(_WIN32)
// Writes all of data, returning false when a write fails or an interrupt stops it.
// A signal ends a write that waits on its reader.
// With an interrupt pending the descriptor gets only what it is ready to take, so an error can still be shown and a stopped reader holds nothing up.
// After either, the reader has an exact beginning of data, and the rest is never sent.
[[nodiscard]] bool write_all(int descriptor, bool waits, const char* data, std::size_t size) noexcept;

// A buffer for an output stream that writes to a descriptor with write_all.
// A terminal receives each line as it ends, as with C's standard output, and other files a full buffer at a time.
// A failed write drops what was buffered, so the stream turns bad but writes again once cleared.
class DescriptorWriteBuffer final : public std::streambuf {
public:
    DescriptorWriteBuffer(int descriptor, std::size_t capacity);
    DescriptorWriteBuffer(const DescriptorWriteBuffer&) = delete;
    DescriptorWriteBuffer& operator=(const DescriptorWriteBuffer&) = delete;

protected:
    int_type overflow(int_type c) override;
    std::streamsize xsputn(const char* data, std::streamsize size) override;
    int sync() override;

private:
    bool drain() noexcept;

    int descriptor_;
    bool waits_;
    bool line_buffered_;
    std::vector<char> buffer_;
    std::size_t used_ = 0;
};

// Sends std::cout and std::cerr through descriptor buffers while it exists, and flushes them and puts the originals back when it ends.
class StandardOutput {
public:
    StandardOutput();
    ~StandardOutput();
    StandardOutput(const StandardOutput&) = delete;
    StandardOutput& operator=(const StandardOutput&) = delete;

private:
    DescriptorWriteBuffer out_;
    DescriptorWriteBuffer err_;
    std::streambuf* saved_out_;
    std::streambuf* saved_err_;
};
#endif

}

#endif
