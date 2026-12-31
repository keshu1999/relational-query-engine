#include "rqe/sql/checked_file.hpp"
#include "rqe/storage/interruptible_io.hpp"

#include <ios>
#include <system_error>

namespace rqe::sql {

CheckedFileBuffer::CheckedFileBuffer(const std::filesystem::path& path)
    : path_(path), file_(open_for_reading(path)), read_state_{file_ != nullptr && can_wait(file_), false} {}

CheckedFileBuffer::~CheckedFileBuffer() {
    if (file_) {
        std::fclose(file_);
    }
}

bool CheckedFileBuffer::is_open() const noexcept {
    return file_ != nullptr;
}

CheckedFileBuffer::int_type CheckedFileBuffer::underflow() {
    if (gptr() < egptr()) {
        return traits_type::to_int_type(*gptr());
    }
    if (!file_) {
        return traits_type::eof();
    }
    // A pipe or terminal is waited for in steps that a pending interrupt ends, which then throws Interrupted.
    int error = 0;
    const std::size_t got = read_file(file_, read_state_, buffer_.data(), buffer_.size(), error);
    if (error != 0) {
        throw std::ios_base::failure("cannot read " + path_.string(), std::error_code{error, std::generic_category()});
    }
    if (got == 0) {
        return traits_type::eof();
    }
    setg(buffer_.data(), buffer_.data(), buffer_.data() + got);
    return traits_type::to_int_type(*gptr());
}

CheckedFileBuffer::pos_type CheckedFileBuffer::seekoff(off_type offset, std::ios_base::seekdir direction,
                                                        std::ios_base::openmode which) {
    if (offset != 0 || direction != std::ios_base::beg || !(which & std::ios_base::in) || !file_ ||
        std::fseek(file_, 0, SEEK_SET) != 0) {
        return pos_type(off_type(-1));
    }
    setg(buffer_.data(), buffer_.data(), buffer_.data());
    read_state_.ended = false;
    return pos_type(0);
}

CheckedFileBuffer::pos_type CheckedFileBuffer::seekpos(pos_type position, std::ios_base::openmode which) {
    return seekoff(off_type(position), std::ios_base::beg, which);
}

}
