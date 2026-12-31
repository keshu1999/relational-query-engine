#ifndef RQE_EXECUTION_INTERRUPT_HPP
#define RQE_EXECUTION_INTERRUPT_HPP

#include <atomic>
#include <cstddef>
#include <stdexcept>

namespace rqe {

// Thrown where work checks for an interrupt, so that it unwinds and its owners remove the files it made.
class Interrupted : public std::runtime_error {
public:
    explicit Interrupted(int signal);
    // The signal that requested the interrupt.
    [[nodiscard]] int signal() const noexcept;

private:
    int signal_;
};

// While one exists, SIGINT, SIGTERM and SIGHUP request an interrupt instead of ending the process at once.
// A signal that was ignored when the first scope began stays ignored, and the last scope to end restores the handling before it.
// Only the main thread creates scopes, and on Windows a scope changes nothing.
class InterruptScope {
public:
    InterruptScope() noexcept;
    ~InterruptScope();
    InterruptScope(const InterruptScope&) = delete;
    InterruptScope& operator=(const InterruptScope&) = delete;
};

namespace detail {

// The signal of the pending interrupt, or 0, which signal handlers set.
extern std::atomic<int> pending_signal;

[[noreturn]] void throw_interrupted(int signal);

#if !defined(_WIN32)
// Read and write as the system calls do, except that inside a scope a signal ends the call with EINTR, even one that would block without end.
// How much an ended call had transferred is unknown, so they serve only work that the interrupt stops.
// Only the thread that creates the scopes calls them.
std::ptrdiff_t interruptible_read(int descriptor, void* data, std::size_t size) noexcept;
std::ptrdiff_t interruptible_write(int descriptor, const void* data, std::size_t size) noexcept;
#endif

}

// The signal of the pending interrupt, or 0 when none is pending.
[[nodiscard]] int pending_interrupt() noexcept;

// Throws Interrupted while an interrupt is pending, and leaves it pending, so every later check throws too.
// The check is one load, made inline, so loops over rows can make it for every row.
inline void check_interrupt() {
    if (const int signal = detail::pending_signal.load(std::memory_order_relaxed)) {
        detail::throw_interrupted(signal);
    }
}

// Requests an interrupt, as a test or another thread may do to stop the work at its next check.
// Unlike the signal itself, it does not end a read or write that has already blocked.
// SIGTERM and SIGHUP replace a pending SIGINT, since they end the process, but SIGINT never replaces them.
void request_interrupt(int signal) noexcept;

// Forgets the pending interrupt, as the shell does once Ctrl-C has cancelled a statement.
void clear_interrupt() noexcept;

// Returns status when no interrupt is pending, and otherwise ends the process by its signal, so the parent sees why it stopped.
// Where the signal cannot end the process, it returns 128 plus the signal, the status a shell reports for one.
[[nodiscard]] int end_if_interrupted(int status);

}

#endif
