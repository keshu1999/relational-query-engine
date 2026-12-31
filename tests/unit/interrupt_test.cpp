#include "rqe/execution/interrupt.hpp"
#include "common/test_helpers.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using rqe::test::require;
using Handler = void (*)(int);

Handler handler_of(int signal) {
    struct sigaction current{};
    require(sigaction(signal, nullptr, &current) == 0, "cannot read a signal's handling");
    return current.sa_handler;
}

// The child's status after it ends, waiting again whenever a signal cuts the wait short.
int wait_for(pid_t child) {
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    require(waited == child, "the child process could not be waited for");
    return status;
}

// Runs the checks in a child process, so a signal that ends it, as one a scope failed to defer would, is reported instead of ending the tests.
// The child prints the message of a failed check before it exits with status 1.
template <class Checks>
void in_child(const Checks& checks) {
    std::cout.flush();
    const pid_t child = fork();
    require(child >= 0, "cannot fork a child for a signal test");
    if (child == 0) {
        // The signals start at their defaults, since a test run in the background may inherit some of them ignored.
        for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
            (void)std::signal(signal, SIG_DFL);
        }
        int status = 0;
        try {
            checks();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "%s\n", error.what());
            status = 1;
        }
        std::_Exit(status);
    }
    const int status = wait_for(child);
    if (WIFSIGNALED(status)) {
        throw std::runtime_error("signal " + std::to_string(WTERMSIG(status)) + " ended the child, so a scope did not defer it");
    }
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the child failed the check it printed above");
}

// A check throws while an interrupt is pending and leaves it pending, so every later check throws too.
void test_checks_throw_while_pending() {
    rqe::clear_interrupt();
    rqe::check_interrupt();
    rqe::request_interrupt(SIGINT);
    require(rqe::pending_interrupt() == SIGINT, "a requested interrupt was not pending");
    for (int check = 0; check < 2; check++) {
        try {
            rqe::check_interrupt();
            throw std::runtime_error("a check ignored a pending interrupt");
        } catch (const rqe::Interrupted& interrupted) {
            require(interrupted.signal() == SIGINT && std::string_view{interrupted.what()} == "interrupted",
                    "a check reported the wrong signal or reason");
        }
    }
    rqe::clear_interrupt();
    require(rqe::pending_interrupt() == 0, "a cleared interrupt stayed pending");
    rqe::check_interrupt();
}

// SIGTERM and SIGHUP end the process, so they replace a pending SIGINT, and nothing replaces them.
void test_ending_signals_outrank_ctrl_c() {
    struct Case {
        int first;
        int second;
        int pending;
    };
    const Case cases[] = {{SIGINT, SIGTERM, SIGTERM}, {SIGTERM, SIGINT, SIGTERM}, {SIGINT, SIGHUP, SIGHUP},
                          {SIGHUP, SIGINT, SIGHUP}, {SIGTERM, SIGHUP, SIGTERM}, {SIGINT, SIGINT, SIGINT}};
    for (const auto& item : cases) {
        rqe::clear_interrupt();
        rqe::request_interrupt(item.first);
        rqe::request_interrupt(item.second);
        require(rqe::pending_interrupt() == item.pending, "a later signal left the wrong interrupt pending");
    }
    rqe::clear_interrupt();
}

// While a scope exists the signals request an interrupt, and the handling from before comes back only when the last scope ends.
void test_scopes_defer_signals() {
    in_child([] {
        for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
            require(handler_of(signal) == SIG_DFL, "a signal did not start with its default handling");
        }
        {
            const rqe::InterruptScope outer;
            {
                const rqe::InterruptScope inner;
                require(std::raise(SIGINT) == 0 && rqe::pending_interrupt() == SIGINT, "a scope did not turn SIGINT into an interrupt");
            }
            require(std::raise(SIGHUP) == 0 && rqe::pending_interrupt() == SIGHUP, "the end of a nested scope stopped deferring SIGHUP");
            rqe::clear_interrupt();
            require(std::raise(SIGTERM) == 0 && rqe::pending_interrupt() == SIGTERM, "a scope did not turn SIGTERM into an interrupt");
        }
        for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
            require(handler_of(signal) == SIG_DFL, "the last scope did not restore the default handling");
        }
    });
}

// A signal the process ignores stays ignored inside a scope, as a command started with nohup expects, and after it.
void test_ignored_signals_stay_ignored() {
    in_child([] {
        require(std::signal(SIGHUP, SIG_IGN) != SIG_ERR, "cannot ignore SIGHUP");
        {
            const rqe::InterruptScope scope;
            require(handler_of(SIGHUP) == SIG_IGN, "a scope replaced the handling of an ignored signal");
            require(std::raise(SIGHUP) == 0 && rqe::pending_interrupt() == 0, "an ignored signal requested an interrupt");
            require(handler_of(SIGINT) != SIG_DFL, "a scope did not defer SIGINT beside an ignored SIGHUP");
        }
        require(handler_of(SIGHUP) == SIG_IGN, "a scope did not leave an ignored signal ignored");
    });
}

// A deferred signal restarts the system call it interrupts, so output to a pipe or a terminal is never cut short.
void test_signals_restart_system_calls() {
    in_child([] {
        int ends[2];
        require(pipe(ends) == 0, "cannot make a pipe");
        const rqe::InterruptScope scope;
        const pthread_t reader = pthread_self();
        std::thread sender([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            pthread_kill(reader, SIGINT);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const char byte = 'x';
            const ssize_t written = write(ends[1], &byte, 1);
            (void)written;
        });
        char byte = 0;
        const ssize_t got = read(ends[0], &byte, 1);
        sender.join();
        require(got == 1 && byte == 'x', "a deferred signal cut a blocking read short");
        require(rqe::pending_interrupt() == SIGINT, "the signal that arrived during the read was lost");
    });
}

// A signal ends a read that is blocked, also when another thread receives it, and afterwards the same signal ends the next one.
// With an interrupt pending a read takes nothing, and outside a scope it waits for its input as a plain read does.
// Input that comes late turns a read that would block without end into a failed check.
void test_signals_end_blocked_reads() {
    in_child([] {
        int ends[2];
        require(pipe(ends) == 0, "cannot make a pipe");
        const auto write_late = [&](std::chrono::milliseconds pause) {
            std::this_thread::sleep_for(pause);
            const char byte = 'x';
            (void)!write(ends[1], &byte, 1);
        };
        char byte = 0;
        {
            const rqe::InterruptScope scope;
            for (const bool elsewhere : {false, false, true}) {
                const pthread_t reader = pthread_self();
                std::atomic<bool> ended{false};
                std::thread sender([&] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    pthread_kill(elsewhere ? pthread_self() : reader, SIGINT);
                    for (int step = 0; step < 1000 && !ended; step++) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                    if (!ended) {
                        write_late(std::chrono::milliseconds(0));
                    }
                });
                const auto got = rqe::detail::interruptible_read(ends[0], &byte, 1);
                const int error = errno;
                ended = true;
                sender.join();
                require(got == -1 && error == EINTR && rqe::pending_interrupt() == SIGINT,
                        elsewhere ? "a signal on another thread did not end a blocked read" : "a signal did not end a blocked read");
                rqe::clear_interrupt();
            }
            write_late(std::chrono::milliseconds(0));
            rqe::request_interrupt(SIGINT);
            require(rqe::detail::interruptible_read(ends[0], &byte, 1) == -1 && errno == EINTR, "a read took input with an interrupt pending");
            rqe::clear_interrupt();
            require(rqe::detail::interruptible_read(ends[0], &byte, 1) == 1, "a read lost the input that an interrupt had kept it from");
        }
        std::thread writer([&] { write_late(std::chrono::milliseconds(50)); });
        const auto got = rqe::detail::interruptible_read(ends[0], &byte, 1);
        writer.join();
        require(got == 1 && byte == 'x', "a read outside a scope did not wait for its input");
    });
}

// A pending interrupt ends the process by its signal, even inside a scope or with the signal blocked, so a parent such as a shell sees why it stopped.
void test_interrupts_end_the_process_by_their_signal() {
    rqe::clear_interrupt();
    require(rqe::end_if_interrupted(3) == 3, "the status changed with no interrupt pending");
    for (const bool blocked : {false, true}) {
        for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
            std::cout.flush();
            const pid_t child = fork();
            require(child >= 0, "cannot fork a child that ends by a signal");
            if (child == 0) {
                sigset_t mask;
                sigemptyset(&mask);
                sigaddset(&mask, signal);
                (void)pthread_sigmask(blocked ? SIG_BLOCK : SIG_UNBLOCK, &mask, nullptr);
                const rqe::InterruptScope scope;
                rqe::request_interrupt(signal);
                std::_Exit(rqe::end_if_interrupted(0) == 0 ? 2 : 3);
            }
            const int status = wait_for(child);
            require(WIFSIGNALED(status) && WTERMSIG(status) == signal,
                    blocked ? "a pending interrupt did not end the process while its signal was blocked"
                            : "a pending interrupt did not end the process by its signal");
        }
    }
}

}

int main() {
    return rqe::test::run_tests({
        {"checks throw while an interrupt is pending", test_checks_throw_while_pending},
        {"ending signals outrank Ctrl-C", test_ending_signals_outrank_ctrl_c},
        {"scopes defer signals", test_scopes_defer_signals},
        {"ignored signals stay ignored", test_ignored_signals_stay_ignored},
        {"signals restart system calls", test_signals_restart_system_calls},
        {"signals end blocked reads", test_signals_end_blocked_reads},
        {"interrupts end the process by their signal", test_interrupts_end_the_process_by_their_signal},
    });
}
