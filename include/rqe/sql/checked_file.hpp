#ifndef RQE_SQL_CHECKED_FILE_HPP
#define RQE_SQL_CHECKED_FILE_HPP

#include "rqe/storage/interruptible_io.hpp"

#include <array>
#include <cstdio>
#include <filesystem>
#include <ios>
#include <streambuf>

namespace rqe::sql {

// A read-only stream buffer over a file whose read errors reach the stream.
// A file stream may report a failed read, such as of a directory, as the end of the file.
// This buffer throws instead, so a stream reading through it becomes bad and, with badbit exceptions, throws.
class CheckedFileBuffer : public std::streambuf {
public:
    // Opens the file for reading, and is_open() tells whether that worked.
    explicit CheckedFileBuffer(const std::filesystem::path& path);
    ~CheckedFileBuffer() override;
    CheckedFileBuffer(const CheckedFileBuffer&) = delete;
    CheckedFileBuffer& operator=(const CheckedFileBuffer&) = delete;

    [[nodiscard]] bool is_open() const noexcept;

protected:
    int_type underflow() override;
    // Only a rewind to the start is supported, as reading a file again from its beginning needs.
    pos_type seekoff(off_type offset, std::ios_base::seekdir direction, std::ios_base::openmode which) override;
    pos_type seekpos(pos_type position, std::ios_base::openmode which) override;

private:
    std::filesystem::path path_;
    std::FILE* file_ = nullptr;
    // Whether reading the file can wait on another process, as for a pipe, and whether its end was read.
    ReadState read_state_;
    std::array<char, 4096> buffer_{};
};

}

#endif
