#include "rqe/sql/checked_file.hpp"

#include <cerrno>
#include <ios>
#include <system_error>

namespace rqe::sql {

CheckedFileBuffer::CheckedFileBuffer(const std::filesystem::path& path) : path_(path) {
#if defined(_WIN32)
    file_ = ::_wfopen(path.c_str(), L"rb");
#else
    file_ = std::fopen(path.c_str(), "rb");
#endif
}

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
    errno = 0;
    const std::size_t got = std::fread(buffer_.data(), 1, buffer_.size(), file_);
    if (got == 0) {
        // Only ferror tells a failed read from the end of the file.
        if (std::ferror(file_)) {
            throw std::ios_base::failure("cannot read " + path_.string(), std::error_code{errno, std::generic_category()});
        }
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
    return pos_type(0);
}

CheckedFileBuffer::pos_type CheckedFileBuffer::seekpos(pos_type position, std::ios_base::openmode which) {
    return seekoff(off_type(position), std::ios_base::beg, which);
}

}
