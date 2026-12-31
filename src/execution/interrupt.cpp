#include "rqe/execution/interrupt.hpp"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <iterator>

#if !defined(_WIN32)
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>
#endif

namespace rqe {

namespace detail {

// A signal handler may only touch lock-free atomics, so the request is one.
std::atomic<int> pending_signal{0};
static_assert(std::atomic<int>::is_always_lock_free);

void throw_interrupted(int signal) {
    throw Interrupted{signal};
}

}

namespace {

#if !defined(_WIN32)
constexpr int handled[] = {SIGINT, SIGTERM, SIGHUP};
// The handling each signal had before the first scope, and whether the scopes replaced it.
struct sigaction before[std::size(handled)];
bool replaced[std::size(handled)];
int scopes = 0;
// The thread that creates the scopes, whether it is in a read or write that a signal ends, and where that call then returns.
pthread_t owner;
std::atomic<bool> transferring{false};
static_assert(std::atomic<bool>::is_always_lock_free);
sigjmp_buf transfer_end;

// A thread other than the owner passes the signal on, so it is handled once and reaches a call the owner is blocked in.
// The jump out of such a call is safe because it leaves only the system call itself.
void on_signal(int signal) {
    const int error = errno;
    if (!pthread_equal(pthread_self(), owner)) {
        (void)pthread_kill(owner, signal);
    } else {
        request_interrupt(signal);
        if (transferring.exchange(false)) {
            siglongjmp(transfer_end, 1);
        }
    }
    errno = error;
}

// Makes the call, which fails with EINTR when an interrupt is pending or a signal requests one before it returns.
// A signal can come just before the call blocks, where neither a check nor an interrupted system call would notice it, so the handler jumps back here.
template <class Call>
std::ptrdiff_t transfer(const Call& call) noexcept {
    if (scopes == 0) {
        return call();
    }
    if (sigsetjmp(transfer_end, 1) == 0) {
        transferring.store(true);
        if (pending_interrupt() == 0) {
            const std::ptrdiff_t done = call();
            transferring.store(false);
            return done;
        }
        transferring.store(false);
    }
    errno = EINTR;
    return -1;
}
#endif

}

Interrupted::Interrupted(int signal) : std::runtime_error("interrupted"), signal_(signal) {}

int Interrupted::signal() const noexcept {
    return signal_;
}

InterruptScope::InterruptScope() noexcept {
#if !defined(_WIN32)
    if (scopes++ > 0) {
        return;
    }
    owner = pthread_self();
    // Restarting interrupted system calls keeps a save that has started whole, and the next check stops the work.
    // Only a read or write that may wait on another process ends early, and the handler ends it.
    struct sigaction deferred{};
    deferred.sa_handler = on_signal;
    sigemptyset(&deferred.sa_mask);
    deferred.sa_flags = SA_RESTART;
    for (std::size_t i = 0; i < std::size(handled); i++) {
        replaced[i] = sigaction(handled[i], nullptr, &before[i]) == 0 && before[i].sa_handler != SIG_IGN &&
                      sigaction(handled[i], &deferred, nullptr) == 0;
    }
#endif
}

InterruptScope::~InterruptScope() {
#if !defined(_WIN32)
    if (--scopes > 0) {
        return;
    }
    for (std::size_t i = 0; i < std::size(handled); i++) {
        if (replaced[i]) {
            (void)sigaction(handled[i], &before[i], nullptr);
        }
    }
#endif
}

int pending_interrupt() noexcept {
    return detail::pending_signal.load();
}

void request_interrupt(int signal) noexcept {
    int current = detail::pending_signal.load();
    while ((current == 0 || (current == SIGINT && signal != SIGINT)) && !detail::pending_signal.compare_exchange_weak(current, signal)) {
    }
}

#if !defined(_WIN32)
std::ptrdiff_t detail::interruptible_read(int descriptor, void* data, std::size_t size) noexcept {
    return transfer([=]() noexcept { return ::read(descriptor, data, size); });
}

std::ptrdiff_t detail::interruptible_write(int descriptor, const void* data, std::size_t size) noexcept {
    return transfer([=]() noexcept { return ::write(descriptor, data, size); });
}
#endif

void clear_interrupt() noexcept {
    detail::pending_signal.store(0);
}

int end_if_interrupted(int status) {
    const int signal = pending_interrupt();
    if (signal == 0) {
        return status;
    }
#if !defined(_WIN32)
    // The handling is set back to the default and the signal unblocked, so raising it ends the process as the signal would have.
    struct sigaction ending{};
    ending.sa_handler = SIG_DFL;
    sigemptyset(&ending.sa_mask);
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, signal);
    if (sigaction(signal, &ending, nullptr) == 0 && pthread_sigmask(SIG_UNBLOCK, &blocked, nullptr) == 0) {
        (void)std::raise(signal);
    }
#endif
    return 128 + signal;
}

}
