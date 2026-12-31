#include "rqe/storage/interruptible_io.hpp"
#include "rqe/execution/interrupt.hpp"
#include "common/crowded_descriptors.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <thread>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace {

using rqe::test::require;
using rqe::test::require_throws;
namespace fs = std::filesystem;

// Long enough for a sanitizer build on a slow machine, while a wait that never ends still fails the test.
constexpr auto patience = std::chrono::seconds(30);

// Runs the check in a child process and fails if it is still running once patience runs out, so a wait that never ends fails instead of hanging.
// The child sends the message of a failed check back through a pipe, and the failure here repeats it.
template <class Check>
void within(const char* name, const Check& check) {
    std::cout.flush();
    int report[2];
    require(pipe(report) == 0, "cannot make a pipe for a child's report");
    const pid_t child = fork();
    require(child >= 0, "cannot fork a child for a test that waits");
    if (child == 0) {
        std::signal(SIGPIPE, SIG_IGN);
        std::signal(SIGINT, SIG_DFL);
        close(report[0]);
        int status = 0;
        try {
            check();
        } catch (const std::exception& error) {
            (void)!write(report[1], error.what(), std::strlen(error.what()));
            status = 1;
        }
        std::_Exit(status);
    }
    close(report[1]);
    const auto deadline = std::chrono::steady_clock::now() + patience;
    int status = 0;
    while (true) {
        const pid_t done = waitpid(child, &status, WNOHANG);
        if (done == child) {
            break;
        }
        require(done == 0 || errno == EINTR, "cannot wait for a test's child");
        if (std::chrono::steady_clock::now() > deadline) {
            kill(child, SIGKILL);
            (void)waitpid(child, &status, 0);
            close(report[0]);
            throw std::runtime_error(std::string{name} + " still waited after " + std::to_string(patience.count()) + " s");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::string message;
    char piece[512];
    for (ssize_t got = 0; (got = read(report[0], piece, sizeof piece)) > 0;) {
        message.append(piece, static_cast<std::size_t>(got));
    }
    close(report[0]);
    if (WIFSIGNALED(status)) {
        throw std::runtime_error(std::string{name} + " ended by signal " + std::to_string(WTERMSIG(status)));
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        throw std::runtime_error(std::string{name} + ": " + message);
    }
}

// Defers signals and sends this process SIGINT after a pause, as Ctrl-C during a wait would.
class LateInterrupt {
public:
    LateInterrupt() : thread_([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        kill(getpid(), SIGINT);
    }) {}
    ~LateInterrupt() { thread_.join(); }
    LateInterrupt(const LateInterrupt&) = delete;
    LateInterrupt& operator=(const LateInterrupt&) = delete;

private:
    rqe::InterruptScope scope_;
    std::thread thread_;
};

struct Pipe {
    int read = -1;
    int write = -1;
};

Pipe make_pipe() {
    int ends[2];
    require(pipe(ends) == 0, "cannot make a pipe");
    return {ends[0], ends[1]};
}

// Fills the pipe until it takes no more, writing without blocking only for the filling.
void fill(int descriptor) {
    const int flags = fcntl(descriptor, F_GETFL);
    require(flags >= 0 && fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) == 0, "cannot fill a pipe without blocking");
    const std::string piece(4096, 'f');
    while (write(descriptor, piece.data(), piece.size()) > 0) {
    }
    require(errno == EAGAIN && fcntl(descriptor, F_SETFL, flags) == 0, "a pipe did not fill");
}

int available(int descriptor) {
    int count = 0;
    require(ioctl(descriptor, FIONREAD, &count) == 0, "cannot count a pipe's bytes");
    return count;
}

// Text whose lines all differ, so a part that is sent twice or out of place shows.
std::string numbered(std::size_t size) {
    std::string text;
    for (int i = 0; text.size() < size; i++) {
        text += std::to_string(i) + '\n';
    }
    text.resize(size);
    return text;
}

// Opens a pseudo-terminal that passes output on unchanged, with the controller as the reading end.
Pipe make_terminal() {
    const int controller = posix_openpt(O_RDWR | O_NOCTTY);
    require(controller >= 0 && grantpt(controller) == 0 && unlockpt(controller) == 0, "cannot open a pseudo-terminal");
    const int terminal = open(ptsname(controller), O_RDWR | O_NOCTTY);
    termios settings{};
    require(terminal >= 0 && tcgetattr(terminal, &settings) == 0, "cannot open the pseudo-terminal's other end");
    settings.c_oflag &= ~static_cast<tcflag_t>(OPOST);
    require(tcsetattr(terminal, TCSANOW, &settings) == 0, "cannot set up the pseudo-terminal");
    return {controller, terminal};
}

// Reads what has arrived by now.
std::string arrived(int descriptor) {
    std::string text(static_cast<std::size_t>(available(descriptor)), ' ');
    require(read(descriptor, text.data(), text.size()) == static_cast<ssize_t>(text.size()), "cannot read what has arrived");
    return text;
}

// Whether this thread is soon the only one of its process, which only Linux lists in a folder, so elsewhere it is taken to be.
bool runs_alone() {
    const fs::path threads = "/proc/self/task";
    for (int i = 0; fs::exists(threads); i++) {
        if (std::distance(fs::directory_iterator{threads}, fs::directory_iterator{}) == 1) {
            return true;
        }
        if (i == 100) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// Reads whatever arrives within the time, which may be nothing.
std::string arriving(int descriptor, std::chrono::milliseconds time) {
    std::string text;
    const auto deadline = std::chrono::steady_clock::now() + time;
    while (std::chrono::steady_clock::now() < deadline) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(descriptor, &set);
        timeval step{0, 20000};
        if (select(descriptor + 1, &set, nullptr, nullptr, &step) > 0) {
            char piece[4096];
            const ssize_t got = read(descriptor, piece, sizeof piece);
            if (got <= 0) {
                break;
            }
            text.append(piece, static_cast<std::size_t>(got));
        }
    }
    return text;
}

// A read from a pipe whose writer stays open and idle waits until an interrupt is pending, and then throws.
void test_reads_end_on_an_interrupt() {
    within("a read from an idle pipe", [] {
        const Pipe ends = make_pipe();
        std::FILE* file = fdopen(ends.read, "rb");
        require(file != nullptr && rqe::can_wait(file), "a pipe was not taken for a file that can wait");
        const LateInterrupt late;
        rqe::ReadState state{true, false};
        char data[16];
        int error = 0;
        require_throws<rqe::Interrupted>([&] { (void)rqe::read_file(file, state, data, sizeof data, error); },
                                         "a read from an idle pipe ignored the interrupt");
    });
}

// A read can block after its input is ready, as from a terminal set to deliver 100 bytes at once, or 25 seconds after the last one.
// A signal ends that read too, well before the terminal does, and the descriptor's flags and the terminal's settings stay as they were.
void test_blocked_terminal_reads_end_on_an_interrupt() {
    within("a read from a terminal that holds its input", [] {
        const int controller = posix_openpt(O_RDWR | O_NOCTTY);
        require(controller >= 0 && grantpt(controller) == 0 && unlockpt(controller) == 0, "cannot open a pseudo-terminal");
        const int terminal = open(ptsname(controller), O_RDWR | O_NOCTTY);
        termios settings{};
        require(terminal >= 0 && tcgetattr(terminal, &settings) == 0, "cannot open the pseudo-terminal's other end");
        settings.c_lflag &= ~static_cast<tcflag_t>(ICANON);
        settings.c_cc[VMIN] = 100;
        settings.c_cc[VTIME] = 250;
        require(tcsetattr(terminal, TCSANOW, &settings) == 0 && write(controller, "a", 1) == 1, "cannot set up the pseudo-terminal");
        const int flags = fcntl(terminal, F_GETFL);
        std::FILE* file = fdopen(terminal, "rb");
        rqe::ReadState state{true, false};
        char data[16];
        int error = 0;
        const auto start = std::chrono::steady_clock::now();
        {
            const LateInterrupt late;
            require_throws<rqe::Interrupted>([&] { (void)rqe::read_file(file, state, data, sizeof data, error); },
                                             "a read blocked on a terminal ignored the interrupt");
        }
        require(std::chrono::steady_clock::now() - start < std::chrono::seconds(12), "a read blocked on a terminal ended only with the terminal's timer");
        termios after{};
        require(fcntl(terminal, F_GETFL) == flags && tcgetattr(terminal, &after) == 0 && after.c_lflag == settings.c_lflag &&
                    after.c_cc[VMIN] == 100 && after.c_cc[VTIME] == 250,
                "a read changed the descriptor's flags or the terminal's settings");
    });
}

// A named pipe opens at once with no writer, and its read waits for one until an interrupt is pending.
// Once a writer comes, its input arrives whole and so does its end, which poll misses on macOS, and a writer may also send nothing.
// A read after the end ends at once, though on macOS waiting on the pipe then waits for a new writer.
void test_named_pipes_open_at_once_and_end(bool crowded) {
    rqe::test::TemporaryDirectory directory;
    const fs::path path = directory.path() / "pipe";
    require(mkfifo(path.c_str(), 0600) == 0, "cannot make a named pipe");
    std::optional<rqe::test::CrowdedDescriptors> crowd;
    if (crowded && !crowd.emplace().possible()) {
        return;
    }
    within("a named pipe without a writer", [&] {
        std::FILE* file = rqe::open_for_reading(path);
        require(file != nullptr && rqe::can_wait(file), "a named pipe without a writer did not open as one that can wait");
        const LateInterrupt late;
        rqe::ReadState state{true, false};
        char data[16];
        int error = 0;
        require_throws<rqe::Interrupted>([&] { (void)rqe::read_file(file, state, data, sizeof data, error); },
                                         "a read from a named pipe without a writer ignored the interrupt");
        std::fclose(file);
    });
    for (const std::string text : {"a,b\n1,x\n", ""}) {
        within(text.empty() ? "a named pipe whose writer sends nothing" : "a named pipe whose writer finishes", [&] {
            std::FILE* file = rqe::open_for_reading(path);
            require(file != nullptr && (fileno(file) >= FD_SETSIZE) == crowded, "a named pipe did not open on the expected descriptor");
            std::atomic<bool> came{false};
            std::thread writer([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                came = true;
                const int out = open(path.c_str(), O_WRONLY);
                (void)!write(out, text.data(), text.size());
                close(out);
            });
            rqe::ReadState state{true, false};
            char data[64];
            int error = 0;
            const std::size_t got = rqe::read_file(file, state, data, sizeof data, error);
            const bool waited = came;
            writer.join();
            require(waited, "a read from a named pipe ended before its writer came");
            require(error == 0 && std::string(data, got) == text && state.ended, "a named pipe's input or its end did not arrive");
            require(rqe::read_file(file, state, data, sizeof data, error) == 0 && error == 0, "a read after a named pipe's end did not end at once");
            std::fclose(file);
        });
    }
}

// A write to a pipe whose reader stays open and idle waits until an interrupt is pending, and then fails.
// The pipe has room for part of the text or for none, where the system would restart the write after the signal.
void test_writes_end_on_an_interrupt(bool room) {
    within(room ? "a write to an idle reader" : "a write to a full pipe", [&] {
        const Pipe ends = make_pipe();
        fill(ends.write);
        char drained[8192];
        require(!room || read(ends.read, drained, sizeof drained) == static_cast<ssize_t>(sizeof drained), "cannot make room in a pipe");
        const LateInterrupt late;
        const std::string text(100000, 'x');
        require(!rqe::write_all(ends.write, true, text.data(), text.size()), "a write to an idle reader did not stop for the interrupt");
    });
}

// With an interrupt pending a write takes only what is ready at once, so a short message still goes out and a full pipe fails at once.
void test_pending_interrupts_write_only_what_is_ready() {
    within("writes with an interrupt pending", [] {
        const Pipe ends = make_pipe();
        rqe::request_interrupt(SIGINT);
        const std::string message = "Error: interrupted\n";
        require(rqe::write_all(ends.write, true, message.data(), message.size()), "a short message was not written with an interrupt pending");
        require(arriving(ends.read, std::chrono::milliseconds(200)) == message, "a short message did not arrive whole");
        fill(ends.write);
        const auto start = std::chrono::steady_clock::now();
        require(!rqe::write_all(ends.write, true, message.data(), message.size()), "a write to a full pipe succeeded");
        require(std::chrono::steady_clock::now() - start < std::chrono::seconds(10), "a write with an interrupt pending waited for its reader");
    });
}

// With an interrupt pending no signal comes to end a write, so one that blocks although its descriptor was ready is given up.
// None of it arrives after the call has returned, so what is written next follows directly on what the call had sent.
// On macOS a socket set to be ready with a single free byte blocks that way, and on Linux a terminal does.
void test_pending_interrupts_give_up_a_blocked_write(bool terminal) {
    within("a write that blocks with an interrupt pending", [&] {
        Pipe ends;
        if (terminal) {
            ends = make_terminal();
        } else {
            int sockets[2];
            const int one = 1;
            require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "cannot make a socket pair");
            (void)setsockopt(sockets[0], SOL_SOCKET, SO_SNDLOWAT, &one, sizeof one);
            ends = {sockets[1], sockets[0]};
        }
        fill(ends.write);
        char drained[64];
        require(read(ends.read, drained, sizeof drained) == static_cast<ssize_t>(sizeof drained), "cannot make room for a write");
        rqe::request_interrupt(SIGINT);
        const std::string message = numbered(4096);
        const auto start = std::chrono::steady_clock::now();
        const bool written = rqe::write_all(ends.write, true, message.data(), message.size());
        require(std::chrono::steady_clock::now() - start < std::chrono::seconds(10), "a blocked write with an interrupt pending was not given up");
        rqe::clear_interrupt();
        require(runs_alone(), "a write that was given up left a thread behind");
        // A terminal's count can miss output that is still on its way, so only a socket shows exactly what had been sent by now.
        std::string received = terminal ? "" : arrived(ends.read);
        const std::string later = arriving(ends.read, std::chrono::milliseconds(300));
        require(terminal || later.empty(), "a write that was given up still sent text after it had returned");
        received += later;
        received.erase(0, received.find_last_of('f') + 1);
        require(message.starts_with(received) && written == (received == message), "a write that was given up did not send a beginning of its text");
        require(rqe::write_all(ends.write, true, "next", 4) && arriving(ends.read, std::chrono::milliseconds(300)) == "next",
                "the next write did not arrive alone");
    });
}

// A reader that catches up as the signal comes still receives an exact beginning of the text, although the pipe has room for more.
// The writer is stopped while the reader empties the pipe, so the signal finds a write under way whose count it cuts off.
void test_interrupted_writes_send_nothing_twice(bool blocking) {
    within("an interrupted write", [&] {
        const std::string text = numbered(1 << 20);
        for (int round = 0; round < 3; round++) {
            const Pipe ends = make_pipe();
            require(blocking || fcntl(ends.write, F_SETFL, O_NONBLOCK) == 0, "cannot make a pipe that never blocks");
            const pid_t writer = fork();
            require(writer >= 0, "cannot fork a writer");
            if (writer == 0) {
                close(ends.read);
                const rqe::InterruptScope scope;
                std::_Exit(rqe::write_all(ends.write, true, text.data(), text.size()) ? 1 : 0);
            }
            close(ends.write);
            for (int last = 0, now = 0; (now = available(ends.read)) == 0 || now != last; last = now) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            int status = 0;
            require(kill(writer, SIGSTOP) == 0 && waitpid(writer, &status, WUNTRACED) == writer && WIFSTOPPED(status), "the writer did not stop");
            std::string received = arrived(ends.read);
            require(kill(writer, SIGINT) == 0 && kill(writer, SIGCONT) == 0, "cannot signal the writer");
            char piece[4096];
            for (ssize_t got = 0; (got = read(ends.read, piece, sizeof piece)) > 0;) {
                received.append(piece, static_cast<std::size_t>(got));
            }
            close(ends.read);
            require(waitpid(writer, &status, 0) == writer && WIFEXITED(status), "the writer did not exit");
            require(text.starts_with(received), "an interrupted write sent something other than a beginning of its text");
            require((WEXITSTATUS(status) == 1) == (received == text), "an interrupted write reported wrongly whether it sent everything");
        }
    });
}

// A long text reaches a reader that drains slowly whole and in order, also through a descriptor that whoever shares it set never to block.
void test_writes_reach_a_slow_reader_whole(bool blocking) {
    within("a write to a slow reader", [&] {
        const Pipe ends = make_pipe();
        require(blocking || fcntl(ends.write, F_SETFL, O_NONBLOCK) == 0, "cannot make a pipe that never blocks");
        std::string text(1 << 20, ' ');
        for (std::size_t i = 0; i < text.size(); i++) {
            text[i] = static_cast<char>('a' + i % 26);
        }
        std::string received;
        std::thread reader([&] {
            char piece[1000];
            ssize_t got = 0;
            while ((got = read(ends.read, piece, sizeof piece)) > 0) {
                received.append(piece, static_cast<std::size_t>(got));
                if (received.size() % 100 == 0) {
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
            }
        });
        const bool written = rqe::write_all(ends.write, true, text.data(), text.size());
        close(ends.write);
        reader.join();
        require(written && received == text, "a long text did not reach a slow reader whole and in order");
    });
}

// The buffer holds a pipe's output until it is full or flushed, drops what a failed write held, and writes again once its stream is cleared.
void test_descriptor_buffers_hold_drop_and_recover() {
    within("a descriptor buffer", [] {
        const Pipe ends = make_pipe();
        rqe::DescriptorWriteBuffer buffer{ends.write, 64};
        std::ostream out{&buffer};
        out << "held\n";
        require(available(ends.read) == 0, "a pipe received a line before a flush or a full buffer");
        out << std::flush;
        require(arriving(ends.read, std::chrono::milliseconds(200)) == "held\n", "a flush did not write what was held");
        const std::string longer(100, 'y');
        out << longer;
        require(arriving(ends.read, std::chrono::milliseconds(200)) == longer, "text longer than the buffer was not written at once");
        fill(ends.write);
        rqe::request_interrupt(SIGINT);
        out << "dropped" << std::flush;
        require(out.bad(), "a write that stopped for an interrupt left its stream good");
        rqe::clear_interrupt();
        while (available(ends.read) > 0) {
            (void)arriving(ends.read, std::chrono::milliseconds(50));
        }
        out.clear();
        out << "after" << std::flush;
        require(out.good() && arriving(ends.read, std::chrono::milliseconds(200)) == "after",
                "a cleared stream did not write again, or wrote what a failed write had dropped");
    });
}

// A terminal receives each line as it ends, while text without a line break waits for one or for a flush.
void test_terminals_receive_each_line() {
    within("a terminal", [] {
        const int controller = posix_openpt(O_RDWR | O_NOCTTY);
        require(controller >= 0 && grantpt(controller) == 0 && unlockpt(controller) == 0, "cannot open a pseudo-terminal");
        const int terminal = open(ptsname(controller), O_RDWR | O_NOCTTY);
        require(terminal >= 0, "cannot open the pseudo-terminal's other end");
        rqe::DescriptorWriteBuffer buffer{terminal, 4096};
        std::ostream out{&buffer};
        out << "one\n";
        require(arriving(controller, std::chrono::milliseconds(500)) == "one\r\n", "a terminal did not receive a line as it ended");
        out << "two";
        require(arriving(controller, std::chrono::milliseconds(200)).empty(), "a terminal received text before its line ended");
        out << std::flush;
        require(arriving(controller, std::chrono::milliseconds(500)) == "two", "a flush did not send a terminal the rest of its line");
    });
}

// Regular files never wait and are read whole, while pipes, sockets and devices can wait.
void test_only_streams_can_wait() {
    rqe::test::TemporaryDirectory directory;
    const fs::path path = directory.path() / "rows.csv";
    std::ofstream{path, std::ios::binary} << "a,b\n1,x\n";
    std::FILE* file = rqe::open_for_reading(path);
    require(file != nullptr && !rqe::can_wait(file), "a regular file was taken for one that can wait");
    rqe::ReadState state{false, false};
    char data[64];
    int error = 0;
    const std::size_t got = rqe::read_file(file, state, data, sizeof data, error);
    std::fclose(file);
    require(error == 0 && std::string(data, got) == "a,b\n1,x\n", "a regular file was not read whole");
    std::FILE* missing = rqe::open_for_reading(directory.path() / "missing.csv");
    require(missing == nullptr && errno == ENOENT, "a missing file opened or did not say why it failed");
    std::FILE* device = rqe::open_for_reading("/dev/null");
    int sockets[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "cannot make a socket pair");
    std::FILE* socket = fdopen(sockets[0], "rb");
    require(device != nullptr && rqe::can_wait(device) && socket != nullptr && rqe::can_wait(socket),
            "a device or socket was taken for a file that cannot wait");
    std::fclose(device);
    std::fclose(socket);
    close(sockets[1]);
}

}

int main() {
    return rqe::test::run_tests({
        {"reads end on an interrupt", test_reads_end_on_an_interrupt},
        {"blocked terminal reads end on an interrupt", test_blocked_terminal_reads_end_on_an_interrupt},
        {"named pipes open at once and end", [] { test_named_pipes_open_at_once_and_end(false); }},
        {"named pipes on high descriptors open at once and end", [] { test_named_pipes_open_at_once_and_end(true); }},
        {"writes end on an interrupt", [] { test_writes_end_on_an_interrupt(true); }},
        {"writes to a full pipe end on an interrupt", [] { test_writes_end_on_an_interrupt(false); }},
        {"pending interrupts write only what is ready", test_pending_interrupts_write_only_what_is_ready},
        {"pending interrupts give up a blocked write", [] { test_pending_interrupts_give_up_a_blocked_write(false); }},
        {"pending interrupts give up a blocked terminal write", [] { test_pending_interrupts_give_up_a_blocked_write(true); }},
        {"interrupted writes send nothing twice", [] { test_interrupted_writes_send_nothing_twice(true); }},
        {"interrupted writes that never block send nothing twice", [] { test_interrupted_writes_send_nothing_twice(false); }},
        {"writes reach a slow reader whole", [] { test_writes_reach_a_slow_reader_whole(true); }},
        {"writes that never block reach a slow reader whole", [] { test_writes_reach_a_slow_reader_whole(false); }},
        {"descriptor buffers hold, drop and recover", test_descriptor_buffers_hold_drop_and_recover},
        {"terminals receive each line", test_terminals_receive_each_line},
        {"only streams can wait", test_only_streams_can_wait},
    });
}
