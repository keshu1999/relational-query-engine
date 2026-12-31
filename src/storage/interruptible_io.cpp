#if defined(__APPLE__)
// Lets select wait on descriptors numbered FD_SETSIZE and above.
#define _DARWIN_UNLIMITED_SELECT 1
#endif

#include "rqe/storage/interruptible_io.hpp"
#include "rqe/execution/interrupt.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iostream>

#if !defined(_WIN32)
#include <chrono>
#include <climits>
#include <exception>
#include <future>
#include <new>

#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/select.h>
#else
#include <poll.h>
#endif
#endif

namespace rqe {

namespace {

#if !defined(_WIN32)
// The longest single wait, which also bounds how long a signal that arrives just before a wait goes unseen.
constexpr int step_milliseconds = 100;

// Pipes, sockets and character devices such as terminals can wait on another process, while regular files and disks cannot.
bool descriptor_can_wait(int descriptor) noexcept {
    struct stat status{};
    return ::fstat(descriptor, &status) == 0 && (S_ISFIFO(status.st_mode) || S_ISSOCK(status.st_mode) || S_ISCHR(status.st_mode));
}

// Waits up to the given time for the descriptor to be ready, returning a positive number if it is, 0 if not, and -1 with errno set on a failure.
int poll_once(int descriptor, bool writing, int milliseconds) noexcept {
#if defined(__APPLE__)
    // Here poll misses the end of a named pipe and fails for devices, which select handles.
    // Each fd_set covers FD_SETSIZE descriptors, so a higher one needs several in a row.
    std::vector<fd_set> sets;
    try {
        sets.resize(static_cast<std::size_t>(descriptor / FD_SETSIZE) + 1);
    } catch (const std::bad_alloc&) {
        errno = ENOMEM;
        return -1;
    }
    FD_SET(descriptor % FD_SETSIZE, &sets.back());
    timeval timeout{0, milliseconds * 1000};
    return select(descriptor + 1, writing ? nullptr : sets.data(), writing ? sets.data() : nullptr, nullptr, &timeout);
#else
    pollfd entry{descriptor, static_cast<short>(writing ? POLLOUT : POLLIN), 0};
    return poll(&entry, 1, milliseconds);
#endif
}

enum class Wait { Ready, Interrupted, Failed };

// Waits until the descriptor is ready, in steps that each end to look for a pending interrupt.
// A failed wait sets errno and is never taken for readiness, since reading a named pipe before its writer comes looks like its end.
Wait wait_for(int descriptor, bool writing) noexcept {
    while (true) {
        const bool pending = pending_interrupt() != 0;
        const int found = poll_once(descriptor, writing, pending ? 0 : step_milliseconds);
        if (found > 0) {
            return Wait::Ready;
        }
        if (found < 0 && errno != EINTR) {
            return Wait::Failed;
        }
        if (pending) {
            return Wait::Interrupted;
        }
    }
}

// A write that another thread makes, whose outcome stays a timeout when the thread is cancelled during it.
struct Attempt {
    int descriptor;
    const char* data;
    std::size_t size;
    ssize_t written = -1;
    int error = ETIMEDOUT;
    std::promise<void> ended{};
};

void* make_attempt(void* argument) {
    Attempt& attempt = *static_cast<Attempt*>(argument);
    const ssize_t written = ::write(attempt.descriptor, attempt.data, attempt.size);
    attempt.error = errno;
    attempt.written = written;
    attempt.ended.set_value();
    return nullptr;
}

// Writes what the descriptor takes within one step, and fails with ETIMEDOUT when that takes longer.
// With an interrupt pending no signal is on its way to end a write that blocks, so a thread makes the write and is cancelled if it does.
// The thread has ended before this returns, so nothing it was given is sent later.
ssize_t write_within_step(int descriptor, const char* data, std::size_t size) noexcept {
    try {
        Attempt attempt{descriptor, data, size};
        const auto ended = attempt.ended.get_future();
        pthread_t thread;
        if (pthread_create(&thread, nullptr, make_attempt, &attempt) != 0) {
            errno = ENOMEM;
            return -1;
        }
        if (ended.wait_for(std::chrono::milliseconds(step_milliseconds)) != std::future_status::ready) {
            (void)pthread_cancel(thread);
        }
        (void)pthread_join(thread, nullptr);
        errno = attempt.error;
        return attempt.written;
    } catch (const std::exception&) {
        errno = ENOMEM;
        return -1;
    }
}
#endif

}

std::FILE* open_for_reading(const std::filesystem::path& path) noexcept {
#if defined(_WIN32)
    return ::_wfopen(path.c_str(), L"rb");
#else
    // Opening a named pipe would wait for a writer where nothing can check for an interrupt, so the first read waits instead.
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (descriptor < 0) {
        return nullptr;
    }
    std::FILE* file = ::fdopen(descriptor, "rb");
    if (!file) {
        const int error = errno;
        ::close(descriptor);
        errno = error;
    }
    return file;
#endif
}

bool can_wait(std::FILE* file) noexcept {
#if defined(_WIN32)
    (void)file;
    return false;
#else
    return descriptor_can_wait(::fileno(file));
#endif
}

std::size_t read_file(std::FILE* file, ReadState& state, char* data, std::size_t size, int& error) {
    error = 0;
#if !defined(_WIN32)
    if (state.waits) {
        const int descriptor = ::fileno(file);
        std::size_t done = 0;
        while (done < size && !state.ended) {
            const Wait waited = wait_for(descriptor, false);
            check_interrupt();
            if (waited == Wait::Failed) {
                error = errno;
                break;
            }
            // A ready descriptor can still block, as when another process takes the input first or a terminal holds out for more of it.
            const ssize_t got = detail::interruptible_read(descriptor, data + done, size - done);
            if (got > 0) {
                done += static_cast<std::size_t>(got);
            } else if (got == 0) {
                state.ended = true;
            } else if (errno != EINTR && errno != EAGAIN) {
                error = errno;
                break;
            }
        }
        return done;
    }
#else
    (void)state;
#endif
    errno = 0;
    const std::size_t done = std::fread(data, 1, size, file);
    if (std::ferror(file)) {
        error = errno != 0 ? errno : EIO;
    }
    return done;
}

#if !defined(_WIN32)
bool write_all(int descriptor, bool waits, const char* data, std::size_t size) noexcept {
    while (size > 0) {
        ssize_t written = -1;
        if (!waits) {
            written = ::write(descriptor, data, size);
        } else if (pending_interrupt() == 0) {
            written = detail::interruptible_write(descriptor, data, size);
            // The reader may already have part of data, and how much is unknown, so sending any of it again could repeat that part.
            if (written < 0 && errno == EINTR && pending_interrupt() != 0) {
                return false;
            }
        } else if (wait_for(descriptor, true) == Wait::Ready) {
            // A ready pipe takes PIPE_BUF bytes without blocking, unless another process fills it first.
            written = write_within_step(descriptor, data, std::min<std::size_t>(size, PIPE_BUF));
        } else {
            return false;
        }
        if (written >= 0) {
            data += written;
            size -= static_cast<std::size_t>(written);
        } else if (errno == EAGAIN) {
            // A descriptor that never blocks, as whoever shares it may have asked, is waited for here instead.
            if (wait_for(descriptor, true) == Wait::Failed) {
                return false;
            }
        } else if (errno != EINTR) {
            return false;
        }
    }
    return true;
}

DescriptorWriteBuffer::DescriptorWriteBuffer(int descriptor, std::size_t capacity)
    : descriptor_(descriptor), waits_(descriptor_can_wait(descriptor)), line_buffered_(::isatty(descriptor) != 0),
      buffer_(std::max<std::size_t>(capacity, 1)) {}

DescriptorWriteBuffer::int_type DescriptorWriteBuffer::overflow(int_type c) {
    if (traits_type::eq_int_type(c, traits_type::eof())) {
        return traits_type::not_eof(c);
    }
    const char byte = traits_type::to_char_type(c);
    return xsputn(&byte, 1) == 1 ? c : traits_type::eof();
}

// No put area is set, so every write comes here and a terminal can be sent each line as it ends.
std::streamsize DescriptorWriteBuffer::xsputn(const char* data, std::streamsize size) {
    const auto count = static_cast<std::size_t>(size);
    if (used_ + count > buffer_.size()) {
        if (!drain()) {
            return 0;
        }
        if (count >= buffer_.size()) {
            return write_all(descriptor_, waits_, data, count) ? size : 0;
        }
    }
    std::memcpy(buffer_.data() + used_, data, count);
    used_ += count;
    if (line_buffered_ && std::memchr(data, '\n', count) != nullptr && !drain()) {
        return 0;
    }
    return size;
}

int DescriptorWriteBuffer::sync() {
    return drain() ? 0 : -1;
}

bool DescriptorWriteBuffer::drain() noexcept {
    const bool written = used_ == 0 || write_all(descriptor_, waits_, buffer_.data(), used_);
    used_ = 0;
    return written;
}

StandardOutput::StandardOutput()
    : out_(STDOUT_FILENO, 8192), err_(STDERR_FILENO, 1024), saved_out_(std::cout.rdbuf(&out_)), saved_err_(std::cerr.rdbuf(&err_)) {}

StandardOutput::~StandardOutput() {
    std::cout.flush();
    std::cerr.flush();
    std::cout.rdbuf(saved_out_);
    std::cerr.rdbuf(saved_err_);
}
#endif

}
