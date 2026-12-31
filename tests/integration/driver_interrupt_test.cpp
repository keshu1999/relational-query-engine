#include "common/crowded_descriptors.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char** environ;

namespace {

using rqe::test::require;
using rqe::test::TemporaryDirectory;
namespace fs = std::filesystem;

std::string driver;

// The longest any step may take, generous enough for a sanitizer build on a slow machine.
constexpr auto patience = std::chrono::seconds(120);

std::string read_file(const fs::path& path) {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

std::vector<std::string> names(const fs::path& folder) {
    std::vector<std::string> found;
    for (const auto& entry : fs::directory_iterator{folder}) {
        found.push_back(entry.path().filename().string());
    }
    std::sort(found.begin(), found.end());
    return found;
}

// This environment with the temporary folder set to tmp.
std::vector<std::string> environment(const fs::path& tmp) {
    std::vector<std::string> variables;
    for (char** variable = environ; *variable; variable++) {
        if (!std::string_view{*variable}.starts_with("TMPDIR=")) {
            variables.emplace_back(*variable);
        }
    }
    variables.push_back("TMPDIR=" + tmp.string() + "/");
    return variables;
}

// The strings as the null-terminated list that exec takes, pointing into the strings.
std::vector<char*> pointers(std::vector<std::string>& strings) {
    std::vector<char*> list;
    for (auto& string : strings) {
        list.push_back(string.data());
    }
    list.push_back(nullptr);
    return list;
}

// Where the driver's standard streams go, each a descriptor or, when negative, its default.
// Input defaults to empty, and output and errors to out.txt and err.txt in the logs folder.
struct Streams {
    int input = -1;
    int output = -1;
    int errors = -1;
};

// Starts the driver with its temporary folder set to tmp and its streams as given.
// SIGINT, SIGTERM and SIGHUP start at their defaults, since a test run in the background may inherit them ignored.
pid_t start(const std::vector<std::string>& arguments, const fs::path& tmp, const fs::path& logs, Streams streams = {}) {
    std::vector<std::string> variables = environment(tmp);
    std::vector<std::string> words{driver};
    words.insert(words.end(), arguments.begin(), arguments.end());
    const std::vector<char*> argv = pointers(words);
    const std::vector<char*> envp = pointers(variables);
    const std::string out = (logs / "out.txt").string();
    const std::string err = (logs / "err.txt").string();
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    sigset_t defaults;
    sigset_t unblocked;
    sigemptyset(&defaults);
    sigemptyset(&unblocked);
    for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
        sigaddset(&defaults, signal);
    }
    require(posix_spawn_file_actions_init(&actions) == 0 && posix_spawnattr_init(&attributes) == 0, "cannot prepare to start the driver");
    const auto stream = [&](int descriptor, int target, const char* path, int flags) {
        return descriptor >= 0 ? posix_spawn_file_actions_adddup2(&actions, descriptor, target)
                               : posix_spawn_file_actions_addopen(&actions, target, path, flags, 0644);
    };
    const bool prepared =
        stream(streams.input, 0, "/dev/null", O_RDONLY) == 0 && stream(streams.output, 1, out.c_str(), O_WRONLY | O_CREAT | O_TRUNC) == 0 &&
        stream(streams.errors, 2, err.c_str(), O_WRONLY | O_CREAT | O_TRUNC) == 0 &&
        posix_spawnattr_setsigdefault(&attributes, &defaults) == 0 && posix_spawnattr_setsigmask(&attributes, &unblocked) == 0 &&
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK) == 0;
    pid_t child = -1;
    const int failure = prepared ? posix_spawn(&child, driver.c_str(), &actions, &attributes, argv.data(), envp.data()) : -1;
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    require(failure == 0, "cannot start the driver");
    return child;
}

// Waits for the child to end and returns its status, killing it and failing with the message once patience runs out.
int finish(pid_t child, const char* message) {
    const auto deadline = std::chrono::steady_clock::now() + patience;
    while (true) {
        int status = 0;
        const pid_t done = waitpid(child, &status, WNOHANG);
        if (done == child) {
            return status;
        }
        require(done == 0 || errno == EINTR, "cannot wait for the driver");
        if (std::chrono::steady_clock::now() > deadline) {
            kill(child, SIGKILL);
            (void)waitpid(child, &status, 0);
            throw std::runtime_error(message);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Waits until the condition holds while the child runs, failing with the message if the child ends first or patience runs out.
// A child that ended is reaped and its status named, and one still running is killed and reaped.
template <class Condition>
void await(pid_t child, const Condition& condition, const std::string& message) {
    const auto deadline = std::chrono::steady_clock::now() + patience;
    while (!condition()) {
        int status = 0;
        const pid_t done = waitpid(child, &status, WNOHANG);
        require(done == 0 || done == child || errno == EINTR, "cannot wait for the driver");
        if (done == child) {
            const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
            throw std::runtime_error(message + ", since it ended first with " + std::to_string(code));
        }
        if (std::chrono::steady_clock::now() > deadline) {
            kill(child, SIGKILL);
            (void)waitpid(child, &status, 0);
            throw std::runtime_error(message + ", after waiting " + std::to_string(patience.count()) + " s");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

// Runs the driver to its end and returns what it printed, failing unless it succeeds.
std::string run_driver(const std::vector<std::string>& arguments, const fs::path& folder) {
    const int status = finish(start(arguments, folder, folder), "the driver did not finish");
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, ("the driver failed: " + read_file(folder / "err.txt")).c_str());
    return read_file(folder / "out.txt");
}

// Sends the signal once the ready condition holds, then requires that the driver ended by it and left no file behind.
// The temporary folder must end empty, and each watched folder as it began.
template <class Ready>
void interrupt(const std::vector<std::string>& arguments, int signal, const Ready& ready, const fs::path& tmp,
               const std::vector<fs::path>& watched, const char* label) {
    const fs::path logs = tmp.parent_path();
    const std::string name = label;
    std::vector<std::vector<std::string>> before;
    for (const auto& folder : watched) {
        before.push_back(names(folder));
    }
    const pid_t child = start(arguments, tmp, logs);
    await(child, ready, name + ": the driver was not ready for the signal");
    require(kill(child, signal) == 0, "cannot signal the driver");
    const int status = finish(child, (name + ": the driver did not stop after the signal").c_str());
    require(WIFSIGNALED(status) && WTERMSIG(status) == signal, (name + ": the driver did not end by the signal").c_str());
    require(fs::is_empty(tmp), (name + ": the driver left run files in its temporary folder").c_str());
    for (std::size_t i = 0; i < watched.size(); i++) {
        require(names(watched[i]) == before[i], (name + ": the driver left a file in " + watched[i].string()).c_str());
    }
    require(read_file(logs / "err.txt").find("interrupted") != std::string::npos, (name + ": the driver did not say it was interrupted").c_str());
}

// A database d whose table t holds 200,000 rows, too many to sort or join in 256 KiB without spilling, beside an empty table u.
// Its table s holds 100,000 rows that share one key, so joining it to itself takes minutes, all in memory.
fs::path make_database(const fs::path& root) {
    const fs::path csv = root / "t.csv";
    const fs::path same = root / "s.csv";
    {
        std::ofstream out{csv, std::ios::binary};
        out << "a,b\n";
        for (std::int64_t i = 0; i < 200000; i++) {
            out << (i * 7919) % 200000 << ",name" << (i * 104729) % 1000003 << '\n';
        }
        std::ofstream shared{same, std::ios::binary};
        shared << "k,v\n";
        for (std::int64_t i = 0; i < 100000; i++) {
            shared << "1," << i << '\n';
        }
    }
    const fs::path data = root / "data";
    run_driver({"sql", "--data", data.string(), "-c", "CREATE DATABASE d", "-c", "USE d", "-c", "CREATE TABLE t FROM '" + csv.string() + "'",
                "-c", "CREATE TABLE u (a INTEGER, b TEXT)", "-c", "CREATE TABLE s FROM '" + same.string() + "'"},
               root);
    return data;
}

// A sort that spills, from the sort and run commands, ends by each signal with every run file removed.
// A benchmark whose sorts stay in memory ends by the signal too, before it reports a pass.
void test_signals_stop_commands_and_remove_their_runs() {
    TemporaryDirectory directory;
    const fs::path csv = directory.path() / "rows.csv";
    {
        std::ofstream out{csv, std::ios::binary};
        out << "a,b\n";
        for (std::int64_t i = 0; i < 200000; i++) {
            out << (i * 7919) % 200000 << ",row" << i << '\n';
        }
    }
    const fs::path tmp = directory.path() / "tmp";
    fs::create_directory(tmp);
    const auto spilled = [&] { return !fs::is_empty(tmp); };
    for (const int signal : {SIGINT, SIGTERM, SIGHUP}) {
        interrupt({"sort", "3000000", "262144"}, signal, spilled, tmp, {}, "sort");
    }
    interrupt({"run", "--input", csv.string(), "--schema", "a:int64,b:string", "--sort", "b", "--memory", "262144"}, SIGINT, spilled, tmp, {},
              "run");
    // A benchmark's sorts fit in memory and spill nothing, so it is signaled once it has had time to start, and it reports no pass.
    const auto started = [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        return true;
    };
    interrupt({"sort-bench", "190000", "100000000"}, SIGTERM, started, tmp, {}, "sort-bench");
    require(read_file(directory.path() / "out.txt").find("PASS") == std::string::npos, "an interrupted benchmark reported a pass");
}

// An INSERT that sorts its rows ends by the signal with no scratch file in the database and its table unchanged.
// A spilled hash join ends the same way, and so does a join held in memory, which makes no files and is signaled once it has had time to start.
void test_signals_stop_statements_and_keep_their_tables() {
    TemporaryDirectory directory;
    const fs::path data = make_database(directory.path());
    const fs::path tmp = directory.path() / "tmp";
    fs::create_directory(tmp);
    const auto tables = names(data / "d");
    const auto staged = [&] { return !fs::is_empty(tmp) && names(data / "d") != tables; };
    for (const int signal : {SIGINT, SIGTERM}) {
        interrupt({"sql", "--data", data.string(), "--memory", "262144", "-c", "USE d", "-c", "INSERT INTO u SELECT a, b FROM t ORDER BY b"}, signal,
                  staged, tmp, {data / "d"}, "INSERT");
    }
    interrupt({"sql", "--data", data.string(), "--memory", "262144", "--hash", "-c", "USE d", "-c", "SELECT COUNT(*) FROM t x JOIN t y ON x.a = y.a"},
              SIGTERM, [&] { return !fs::is_empty(tmp); }, tmp, {data / "d"}, "hash join");
    const auto joining = [&] {
        if (read_file(directory.path() / "out.txt") != "Using database d.\n") {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        return true;
    };
    interrupt({"sql", "--data", data.string(), "-c", "USE d", "-c", "SELECT COUNT(*) FROM s x JOIN s y ON x.k = y.k"}, SIGINT, joining, tmp,
              {data / "d"}, "join in memory");
    const std::string counted = run_driver({"sql", "--data", data.string(), "-c", "USE d", "-c", ".mode csv", "-c", "SELECT COUNT(*) AS n FROM u"},
                                           directory.path());
    require(counted == "Using database d.\nn\n0\n", ("an interrupted INSERT changed its table: " + counted).c_str());
}

// While the shell waits for its next statement nothing needs removing, so a signal still ends it at once.
void test_signals_end_a_waiting_shell_at_once() {
    TemporaryDirectory directory;
    const fs::path data = make_database(directory.path());
    for (const int signal : {SIGINT, SIGTERM}) {
        int ends[2];
        require(pipe(ends) == 0 && fcntl(ends[0], F_SETFD, FD_CLOEXEC) == 0 && fcntl(ends[1], F_SETFD, FD_CLOEXEC) == 0,
                "cannot make a pipe for the shell's input");
        const pid_t child = start({"sql", "--data", data.string()}, directory.path(), directory.path(), Streams{ends[0]});
        close(ends[0]);
        const std::string statement = "USE d;\n";
        require(write(ends[1], statement.data(), statement.size()) == static_cast<ssize_t>(statement.size()), "cannot write to the shell");
        await(child, [&] { return read_file(directory.path() / "out.txt") == "Using database d.\n"; }, "the shell did not run its first statement");
        require(kill(child, signal) == 0, "cannot signal the shell");
        const int status = finish(child, "the shell did not end at once while it waited for input");
        close(ends[1]);
        require(WIFSIGNALED(status) && WTERMSIG(status) == signal, "a waiting shell did not end by the signal");
    }
}

// The bytes waiting in a pipe, or -1 when they cannot be counted.
int queued(int descriptor) {
    int count = 0;
    return ioctl(descriptor, FIONREAD, &count) == 0 ? count : -1;
}

// A pipe whose ends are closed when the driver starts, so that only the descriptors handed to it reach the driver.
std::pair<int, int> make_pipe() {
    int ends[2];
    require(pipe(ends) == 0 && fcntl(ends[0], F_SETFD, FD_CLOEXEC) == 0 && fcntl(ends[1], F_SETFD, FD_CLOEXEC) == 0, "cannot make a pipe");
    return {ends[0], ends[1]};
}

// Waits until the driver has stalled on its output, which is when the pipe holds some that has stopped growing.
void await_stall(pid_t child, int reader) {
    int last = -1;
    await(child, [&] {
        const int now = queued(reader);
        const bool stalled = now >= 4096 && now == last;
        last = now;
        std::this_thread::sleep_for(std::chrono::milliseconds(stalled ? 0 : 200));
        return stalled;
    }, "the driver did not stall on its output");
}

// Takes what the pipe holds, without waiting for more, and returns whether its writers may still send some.
bool take(int reader, std::string& received) {
    pollfd entry{reader, POLLIN, 0};
    char piece[65536];
    while (poll(&entry, 1, 0) > 0) {
        const ssize_t got = read(reader, piece, sizeof piece);
        if (got <= 0) {
            return false;
        }
        received.append(piece, static_cast<std::size_t>(got));
    }
    return true;
}

// Stops the driver, which is stalled on the pipe, while its reader catches up, so that a signal then finds a write under way and room for more.
void catch_up(pid_t child, int reader, std::string& received) {
    int status = 0;
    require(kill(child, SIGSTOP) == 0 && waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status), "cannot stop the driver");
    require(take(reader, received), "the driver closed its output early");
}

// Output to a pipe whose reader stays open and never reads stalls the driver, and one signal still ends it soon, removing its run files.
// With its errors in a file it says it was interrupted, and with its errors on the same stalled pipe it ends all the same.
// Both the shell and the run command, which share no output code, end this way.
void test_one_signal_ends_a_stalled_output() {
    TemporaryDirectory directory;
    const fs::path data = make_database(directory.path());
    const fs::path tmp = directory.path() / "tmp";
    fs::create_directory(tmp);
    const auto tables = names(data / "d");
    const std::vector<std::string> shell{"sql", "--data", data.string(), "--memory", "1048576", "-c", "USE d", "-c", ".mode csv",
                                         "-c", "SELECT a, b FROM t ORDER BY b"};
    const std::vector<std::string> run{"run", "--input", (directory.path() / "t.csv").string(), "--schema", "a:int64,b:string",
                                       "--sort", "b", "--memory", "1048576"};
    struct Case {
        const std::vector<std::string>& arguments;
        bool joined;
        int signal;
    };
    for (const Case& item : {Case{shell, false, SIGINT}, Case{shell, true, SIGTERM}, Case{run, false, SIGINT}}) {
        const bool joined = item.joined;
        const int signal = item.signal;
        const auto [reader, writer] = make_pipe();
        const pid_t child = start(item.arguments, tmp, directory.path(), Streams{-1, writer, joined ? writer : -1});
        close(writer);
        await_stall(child, reader);
        require(kill(child, signal) == 0, "cannot signal the driver");
        const int status = finish(child, "one signal did not end a driver stalled on its output");
        close(reader);
        require(WIFSIGNALED(status) && WTERMSIG(status) == signal, "a driver stalled on its output did not end by the signal");
        require(fs::is_empty(tmp) && names(data / "d") == tables, "a driver stalled on its output left a file behind");
        const std::string said = joined ? "" : read_file(directory.path() / "err.txt");
        require(joined || (said.find("interrupted") != std::string::npos && said.find("Cannot write") == std::string::npos),
                ("a driver stalled on its output did not say it was interrupted: " + said).c_str());
    }
}

// A table n of 30,000 rows in database d, whose results are far longer than a pipe holds, and the CSV file it came from.
fs::path make_numbered_database(const fs::path& root) {
    const fs::path csv = root / "n.csv";
    {
        std::ofstream out{csv, std::ios::binary};
        out << "n,label\n";
        for (int i = 0; i < 30000; i++) {
            out << i << ",entry-" << i << '\n';
        }
    }
    const fs::path data = root / "data";
    run_driver({"sql", "--data", data.string(), "-c", "CREATE DATABASE d", "-c", "USE d", "-c", "CREATE TABLE n FROM '" + csv.string() + "'"}, root);
    return data;
}

// A signal that comes as the reader catches up cuts a result short, and what arrived is an exact beginning of the whole result.
// The statement is reported as interrupted, not as finished.
void test_interrupted_results_repeat_nothing() {
    TemporaryDirectory directory;
    const fs::path data = make_numbered_database(directory.path());
    const std::vector<std::string> table{"sql", "--data", data.string(), "-c", "USE d", "-c", "SELECT n, label FROM n"};
    const std::vector<std::string> csv{"sql", "--data", data.string(), "-c", "USE d", "-c", ".mode csv", "-c", "SELECT n, label FROM n"};
    const std::vector<std::string> run{"run", "--input", (directory.path() / "n.csv").string(), "--schema", "n:int64,label:string"};
    struct Case {
        const std::vector<std::string>& arguments;
        int signal;
    };
    for (const Case& item : {Case{table, SIGINT}, Case{csv, SIGINT}, Case{csv, SIGTERM}, Case{run, SIGHUP}}) {
        const std::string whole = run_driver(item.arguments, directory.path());
        const auto [reader, writer] = make_pipe();
        const pid_t child = start(item.arguments, directory.path(), directory.path(), Streams{-1, writer});
        close(writer);
        await_stall(child, reader);
        std::string received;
        catch_up(child, reader, received);
        require(kill(child, item.signal) == 0 && kill(child, SIGCONT) == 0, "cannot signal the driver");
        const auto deadline = std::chrono::steady_clock::now() + patience;
        while (take(reader, received) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const int status = finish(child, "one signal did not end a driver whose reader caught up");
        close(reader);
        require(WIFSIGNALED(status) && WTERMSIG(status) == item.signal, "a driver whose reader caught up did not end by the signal");
        require(received.size() < whole.size() && whole.starts_with(received), "an interrupted result was not a beginning of the whole result");
        const std::string said = read_file(directory.path() / "err.txt");
        require(said.find("interrupted\n") != std::string::npos && said.find("finished") == std::string::npos,
                ("an interrupted result was reported wrongly: " + said).c_str());
    }
}

// Opens the named pipe for writing once the driver has opened it for reading, which a writer that does not block can tell.
// A driver that gives up on the pipe before a writer comes fails here.
int open_writer(pid_t child, const fs::path& fifo) {
    int writer = -1;
    await(child, [&] {
        writer = open(fifo.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        return writer >= 0;
    }, "the driver did not wait on the named pipe for a writer");
    return writer;
}

// A named pipe whose writer finishes is read to its end, and a statement waiting on one ends at one signal.
// That holds whether the writer stays open and idle or never comes, and while the pipe's columns are inferred too.
// The writer stays open until the driver has ended, and the driver leaves no file and no table behind.
void test_one_signal_ends_a_stalled_input() {
    TemporaryDirectory directory;
    const fs::path data = directory.path() / "data";
    run_driver({"sql", "--data", data.string(), "-c", "CREATE DATABASE d"}, directory.path());
    const fs::path tmp = directory.path() / "tmp";
    fs::create_directory(tmp);
    const fs::path fifo = directory.path() / "rows.fifo";
    require(mkfifo(fifo.c_str(), 0600) == 0, "cannot make a named pipe");
    const std::string declared = "CREATE TABLE stage (a INTEGER) FROM '" + fifo.string() + "'";
    const pid_t reading = start({"sql", "--data", data.string(), "-c", "USE d", "-c", declared, "-c", "DROP TABLE stage"}, tmp, directory.path());
    const int finishing = open_writer(reading, fifo);
    const std::string rows = "a\n1\n2\n";
    require(write(finishing, rows.data(), rows.size()) == static_cast<ssize_t>(rows.size()), "cannot write to the named pipe");
    close(finishing);
    const int read_status = finish(reading, "a statement did not finish reading a named pipe whose writer finished");
    require(WIFEXITED(read_status) && WEXITSTATUS(read_status) == 0 && read_file(directory.path() / "out.txt").find("created with 2 rows") != std::string::npos,
            "a named pipe whose writer finished was not read to its end");
    const auto tables = names(data / "d");
    struct Case {
        std::string statement;
        std::string sent;
        bool writes;
        int signal;
    };
    for (const Case& item : {Case{declared, "a\n1\n", true, SIGINT}, Case{declared, "", false, SIGTERM},
                             Case{"CREATE TABLE stage FROM '" + fifo.string() + "'", "a", true, SIGHUP}}) {
        const pid_t child = start({"sql", "--data", data.string(), "-c", "USE d", "-c", item.statement}, tmp, directory.path());
        int writer = -1;
        if (item.writes) {
            writer = open_writer(child, fifo);
            require(write(writer, item.sent.data(), item.sent.size()) == static_cast<ssize_t>(item.sent.size()), "cannot write to the named pipe");
        } else {
            await(child, [&] { return read_file(directory.path() / "out.txt") == "Using database d.\n"; }, "the driver did not start its statement");
        }
        // The statement then waits on the pipe, so the signal finds it there.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        require(kill(child, item.signal) == 0, "cannot signal the driver");
        const int status = finish(child, "one signal did not end a statement waiting on a named pipe");
        if (writer >= 0) {
            close(writer);
        }
        require(WIFSIGNALED(status) && WTERMSIG(status) == item.signal, "a statement waiting on a named pipe did not end by the signal");
        require(read_file(directory.path() / "err.txt").find("interrupted") != std::string::npos,
                "a statement waiting on a named pipe did not say it was interrupted");
        require(fs::is_empty(tmp) && names(data / "d") == tables, "a statement waiting on a named pipe left a file or a table behind");
    }
}

// Opens a pseudo-terminal whose controller is closed when the driver starts, and names its terminal.
std::pair<int, std::string> open_terminal() {
    const int controller = posix_openpt(O_RDWR | O_NOCTTY);
    require(controller >= 0 && fcntl(controller, F_SETFD, FD_CLOEXEC) == 0 && grantpt(controller) == 0 && unlockpt(controller) == 0,
            "cannot open a pseudo-terminal");
    const char* terminal = ptsname(controller);
    require(terminal != nullptr, "cannot name the pseudo-terminal");
    return {controller, terminal};
}

// A read from a terminal set to deliver 100 bytes at once, or 25 seconds after the last one, blocks once a byte has come.
// One signal ends a statement in that read well before the terminal does, and the terminal, shared with the driver, keeps its settings and flags.
void test_one_signal_ends_a_blocked_terminal_read() {
    TemporaryDirectory directory;
    const fs::path data = directory.path() / "data";
    run_driver({"sql", "--data", data.string(), "-c", "CREATE DATABASE d"}, directory.path());
    const fs::path tmp = directory.path() / "tmp";
    fs::create_directory(tmp);
    const auto tables = names(data / "d");
    const auto [controller, name] = open_terminal();
    const int terminal = open(name.c_str(), O_RDWR | O_NOCTTY | O_CLOEXEC);
    termios settings{};
    require(terminal >= 0 && tcgetattr(terminal, &settings) == 0, "cannot open the pseudo-terminal");
    settings.c_lflag &= ~static_cast<tcflag_t>(ICANON);
    settings.c_cc[VMIN] = 100;
    settings.c_cc[VTIME] = 250;
    require(tcsetattr(terminal, TCSANOW, &settings) == 0, "cannot set up the pseudo-terminal");
    const int flags = fcntl(terminal, F_GETFL);
    const pid_t child = start({"sql", "--data", data.string(), "-c", "USE d", "-c", "CREATE TABLE r (a INTEGER) FROM '/dev/fd/0'"}, tmp,
                              directory.path(), Streams{terminal});
    await(child, [&] { return names(data / "d") != tables; }, "the driver did not start its statement");
    require(write(controller, "a", 1) == 1, "cannot type at the pseudo-terminal");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto sent = std::chrono::steady_clock::now();
    require(kill(child, SIGTERM) == 0, "cannot signal the driver");
    const int status = finish(child, "one signal did not end a blocked terminal read");
    const auto took = std::chrono::steady_clock::now() - sent;
    termios after{};
    const bool kept = tcgetattr(terminal, &after) == 0 && after.c_lflag == settings.c_lflag && after.c_cc[VMIN] == 100 && after.c_cc[VTIME] == 250 &&
                      fcntl(terminal, F_GETFL) == flags;
    close(terminal);
    close(controller);
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM, "a blocked terminal read did not end by the signal");
    require(took < std::chrono::seconds(12), "a blocked terminal read ended only with the terminal's timer");
    require(kept, "the driver changed the settings or flags of a terminal it shares");
    require(fs::is_empty(tmp) && names(data / "d") == tables, "a blocked terminal read left a file or a table behind");
}

// A driver that inherits many descriptors still waits for a script from a named pipe, and runs it once its writer comes.
// An import from a pipe it inherits, whose writer stays open and idle, still ends at one signal with no file left.
void test_many_descriptors_change_nothing() {
    TemporaryDirectory directory;
    const fs::path data = directory.path() / "data";
    run_driver({"sql", "--data", data.string(), "-c", "CREATE DATABASE d"}, directory.path());
    const fs::path tmp = directory.path() / "tmp";
    fs::create_directory(tmp);
    const fs::path fifo = directory.path() / "script.fifo";
    require(mkfifo(fifo.c_str(), 0600) == 0, "cannot make a named pipe");
    const auto tables = names(data / "d");
    const rqe::test::CrowdedDescriptors crowded;
    if (!crowded.possible()) {
        return;
    }
    const pid_t scripted = start({"sql", "--data", data.string(), "-f", fifo.string()}, tmp, directory.path());
    // A driver that takes the missing writer for the end of the script has finished by now.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const int writing = open_writer(scripted, fifo);
    const std::string script = "SELECT 37 AS expected;\n";
    require(write(writing, script.data(), script.size()) == static_cast<ssize_t>(script.size()), "cannot write to the named pipe");
    close(writing);
    const int ran = finish(scripted, "a script from a named pipe did not finish");
    require(WIFEXITED(ran) && WEXITSTATUS(ran) == 0 && read_file(directory.path() / "out.txt").find("37") != std::string::npos,
            "a script from a named pipe did not run");
    const auto [reader, writer] = make_pipe();
    const pid_t child = start({"sql", "--data", data.string(), "-c", "USE d", "-c", "CREATE TABLE r (a INTEGER) FROM '/dev/fd/0'"}, tmp,
                              directory.path(), Streams{reader});
    close(reader);
    await(child, [&] { return names(data / "d") != tables; }, "the driver did not start its statement");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    require(kill(child, SIGTERM) == 0, "cannot signal the driver");
    const int status = finish(child, "one signal did not end an import from an inherited pipe");
    close(writer);
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM, "an import from an inherited pipe did not end by the signal");
    require(fs::is_empty(tmp) && names(data / "d") == tables, "an import from an inherited pipe left a file or a table behind");
}

// Starts the driver as a session leader whose controlling terminal, and standard input, is the given terminal.
// Ctrl-C typed at that terminal then reaches the driver as SIGINT, while its errors go to err.txt in logs.
// Its output goes to the given descriptor, or to out.txt in logs when that is negative.
pid_t start_at_terminal(const std::vector<std::string>& arguments, const fs::path& tmp, const fs::path& logs, const std::string& terminal,
                        int destination = -1) {
    std::vector<std::string> variables = environment(tmp);
    std::vector<std::string> words{driver};
    words.insert(words.end(), arguments.begin(), arguments.end());
    const std::vector<char*> argv = pointers(words);
    const std::vector<char*> envp = pointers(variables);
    const std::string out = (logs / "out.txt").string();
    const std::string err = (logs / "err.txt").string();
    struct sigaction defaults{};
    defaults.sa_handler = SIG_DFL;
    sigset_t none;
    sigemptyset(&none);
    const pid_t child = fork();
    require(child >= 0, "cannot start the driver at a terminal");
    if (child == 0) {
        // Only calls that are safe after fork run here, before the driver replaces this process.
        const int input = setsid() < 0 ? -1 : open(terminal.c_str(), O_RDWR | O_NOCTTY);
        const int output = destination >= 0 ? destination : open(out.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        const int errors = open(err.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        const bool ready = input > 2 && output > 2 && errors > 2 && ioctl(input, TIOCSCTTY, 0) == 0 && dup2(input, 0) == 0 && dup2(output, 1) == 1 &&
                           dup2(errors, 2) == 2 && close(input) == 0 && close(output) == 0 && close(errors) == 0 &&
                           sigaction(SIGINT, &defaults, nullptr) == 0 && sigaction(SIGTERM, &defaults, nullptr) == 0 &&
                           sigaction(SIGHUP, &defaults, nullptr) == 0 && sigprocmask(SIG_SETMASK, &none, nullptr) == 0;
        if (ready) {
            execve(argv[0], argv.data(), envp.data());
        }
        _exit(127);
    }
    return child;
}

// One Ctrl-C at a terminal cancels a statement waiting on a named pipe whose writer stays open and idle, and the session goes on.
// It cancels a script that waits for its text there too, and what the script has so far does not run.
// The next statement runs each time, and .quit then ends the shell with status 0, with no file or table left by the cancelled statement.
void test_one_ctrl_c_cancels_what_a_terminal_waits_for() {
    TemporaryDirectory directory;
    const fs::path data = make_database(directory.path());
    const fs::path tmp = directory.path() / "tmp";
    fs::create_directory(tmp);
    const fs::path fifo = directory.path() / "rows.fifo";
    require(mkfifo(fifo.c_str(), 0600) == 0, "cannot make a named pipe");
    const auto tables = names(data / "d");
    const auto [controller, terminal] = open_terminal();
    const pid_t child = start_at_terminal({"sql", "--data", data.string()}, tmp, directory.path(), terminal);
    const auto type = [&, terminal_end = controller](const std::string& text) {
        require(write(terminal_end, text.data(), text.size()) == static_cast<ssize_t>(text.size()), "cannot type at the terminal");
    };
    const auto shows = [&](const std::string& text) {
        return [&directory, text] { return read_file(directory.path() / "out.txt").find(text) != std::string::npos; };
    };
    type("USE d;\n");
    await(child, shows("Using database d."), "the shell at a terminal did not run its first statement");
    std::string reported;
    struct Case {
        std::string input;
        std::string sent;
        std::string answer;
    };
    for (const Case& item : {Case{"CREATE TABLE stage (a INTEGER) FROM '" + fifo.string() + "';", "a\n1\n", "after import"},
                             Case{".read '" + fifo.string() + "'", "SELECT 'partial script'", "after script"}}) {
        type(item.input + "\n");
        const int writer = open_writer(child, fifo);
        require(write(writer, item.sent.data(), item.sent.size()) == static_cast<ssize_t>(item.sent.size()), "cannot write to the named pipe");
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        type("\x03");
        reported += "Error: interrupted\n";
        await(child, [&] { return read_file(directory.path() / "err.txt") == reported; }, "Ctrl-C did not cancel " + item.input);
        type("SELECT '" + item.answer + "' AS x;\n");
        await(child, shows(item.answer), "the statement after Ctrl-C did not run");
        // The writer stays open and idle until the session has gone on.
        close(writer);
    }
    type(".quit\n");
    const int status = finish(child, "the shell at a terminal did not quit");
    close(controller);
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the shell at a terminal did not end with status 0 after Ctrl-C");
    require(!shows("partial script")(), "what a cancelled script had so far still ran");
    require(fs::is_empty(tmp) && names(data / "d") == tables, "a statement cancelled at a terminal left a file or a table behind");
}

// Ctrl-C at a terminal cuts a result short as its reader catches up, and the session goes on.
// The next prompt and result follow directly on the beginning of the first result, with nothing sent twice or late.
void test_a_session_goes_on_after_an_interrupted_result() {
    TemporaryDirectory directory;
    const fs::path data = make_numbered_database(directory.path());
    const std::string rows = read_file(directory.path() / "n.csv");
    const auto [controller, terminal] = open_terminal();
    const auto [reader, writer] = make_pipe();
    const pid_t child = start_at_terminal({"sql", "--data", data.string()}, directory.path(), directory.path(), terminal, writer);
    close(writer);
    const auto type = [terminal_end = controller](const std::string& text) {
        require(write(terminal_end, text.data(), text.size()) == static_cast<ssize_t>(text.size()), "cannot type at the terminal");
    };
    type("USE d;\n.mode csv\nSELECT n, label FROM n;\n");
    await_stall(child, reader);
    std::string received;
    catch_up(child, reader, received);
    type("\x03");
    require(kill(child, SIGCONT) == 0, "cannot resume the shell");
    await(child, [&, from = reader] { return take(from, received) && read_file(directory.path() / "err.txt") == "Error: interrupted\n"; },
          "Ctrl-C did not cancel a result whose reader caught up");
    type("SELECT 4242 AS x;\n");
    const std::string next = "rqe(d)> x\n4242\nrqe(d)> ";
    await(child, [&, from = reader] { return take(from, received) && received.ends_with(next); }, "the statement after an interrupted result did not run");
    type(".quit\n");
    const int status = finish(child, "the shell did not quit after an interrupted result");
    close(controller);
    close(reader);
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the shell did not end with status 0 after an interrupted result");
    const std::size_t first = received.find("n,label\n");
    require(first != std::string::npos, "the interrupted result never began");
    const std::string cut = received.substr(first, received.size() - next.size() - first);
    require(cut.size() < rows.size() && rows.starts_with(cut), "something came between an interrupted result and the next prompt");
}

// A signal that comes once an INSERT has started growing its table lets the append finish and be reported, and the statement after it never runs.
// The driver is stopped while the table grows, to send the signal there, and an attempt that comes too late is made again.
void test_signals_wait_for_a_started_append() {
    TemporaryDirectory directory;
    const fs::path data = make_database(directory.path());
    const fs::path tmp = directory.path() / "tmp";
    fs::create_directory(tmp);
    const fs::path table = data / "d" / "u.csv";
    // A small budget copies the rows a kilobyte at a time, which keeps the append running long enough to catch.
    const std::vector<std::string> insert{"sql", "--data", data.string(), "--memory", "16384", "-c", "USE d", "-c", "INSERT INTO u SELECT a, b FROM t"};
    const auto empty = fs::file_size(table);
    run_driver(insert, directory.path());
    const auto appended = fs::file_size(table) - empty;
    auto arguments = insert;
    arguments.insert(arguments.end(), {"-c", "INSERT INTO u VALUES (-1, 'next')"});
    const auto tables = names(data / "d");
    for (int attempt = 0; attempt < 20; attempt++) {
        const auto initial = fs::file_size(table);
        const pid_t child = start(arguments, tmp, directory.path());
        await(child, [&] {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            return fs::file_size(table) != initial;
        }, "the driver did not start its append");
        require(kill(child, SIGSTOP) == 0, "cannot stop the driver");
        int status = 0;
        require(waitpid(child, &status, WUNTRACED) == child, "cannot wait for the driver to stop");
        if (!WIFSTOPPED(status)) {
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the driver failed during its append");
            continue;
        }
        const auto size = fs::file_size(table);
        const bool growing = size < initial + appended;
        if (growing) {
            require(kill(child, SIGTERM) == 0, "cannot signal the driver");
        }
        require(kill(child, SIGCONT) == 0, "cannot resume the driver");
        status = finish(child, "the driver did not finish its append");
        if (!growing) {
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the driver failed after its append");
            continue;
        }
        require(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM, "a signal during an append did not end the driver");
        require(fs::file_size(table) == initial + appended, "an append that had started did not finish, or the statement after it ran");
        require(fs::is_empty(tmp) && names(data / "d") == tables, "a signal during an append left a file behind");
        require(read_file(directory.path() / "out.txt") == "Using database d.\n200000 rows inserted.\n",
                "an append that a signal let finish was not reported, or the statement after it ran");
        require(read_file(directory.path() / "err.txt") == "Warning: the statement finished, but an interrupt stopped the input after it\n",
                "a signal during an append was reported as a failure, or not at all");
        return;
    }
    throw std::runtime_error("no attempt stopped the driver while its append ran");
}

// A signal that comes before an UPDATE or INSERT changes its table leaves the table as it was, early as the new rows are staged or late as they are checked.
// The statement after it never runs, and the staged rows are removed.
// A late signal comes at a share of an uninterrupted statement's time, the latest first, and a share that comes after the change is tried earlier.
void test_signals_before_a_change_leave_the_table() {
    TemporaryDirectory directory;
    const fs::path csv = directory.path() / "vals.csv";
    {
        std::ofstream out{csv, std::ios::binary};
        out << "k\n";
        for (std::int64_t i = 0; i < 200000; i++) {
            out << (i * 7919) % 200000 << '\n';
        }
    }
    const fs::path data = directory.path() / "data";
    // A UNIQUE column makes each statement check its staged rows before it changes the table.
    run_driver({"sql", "--data", data.string(), "-c", "CREATE DATABASE d", "-c", "USE d",
                "-c", "CREATE TABLE vals (k INTEGER UNIQUE) FROM '" + csv.string() + "'"},
               directory.path());
    const fs::path tmp = directory.path() / "tmp";
    fs::create_directory(tmp);
    const fs::path table = data / "d" / "vals.csv";
    const std::string original = read_file(table);
    const auto tables = names(data / "d");
    const auto staged = [&] {
        for (const auto& entry : fs::directory_iterator{data / "d"}) {
            if (entry.path().filename().string().starts_with(".scratch-")) {
                return entry.path();
            }
        }
        return fs::path{};
    };
    for (const std::string statement : {"UPDATE vals SET k = k + 1000000", "INSERT INTO vals VALUES (300000)"}) {
        const std::string what = "a signal before an " + statement.substr(0, statement.find(' ')) + " made its change";
        const std::vector<std::string> change{"sql", "--data", data.string(), "-c", "USE d", "-c", statement};
        const pid_t control = start(change, tmp, directory.path());
        await(control, [&] { return !staged().empty(); }, "the driver did not stage its new rows");
        const auto began = std::chrono::steady_clock::now();
        const int finished = finish(control, "the driver did not finish its change");
        const auto span = std::chrono::steady_clock::now() - began;
        require(WIFEXITED(finished) && WEXITSTATUS(finished) == 0 && read_file(table) != original, "an uninterrupted change did not change its table");
        std::ofstream{table, std::ios::binary | std::ios::trunc} << original;
        auto arguments = change;
        arguments.insert(arguments.end(), {"-c", "INSERT INTO vals VALUES (-1)"});
        const std::vector<double> early(20, 0.0);
        const std::vector<double> late{0.95, 0.9, 0.85, 0.8, 0.75, 0.7, 0.6, 0.5, 0.4, 0.3};
        for (const auto& shares : {early, late}) {
            bool sent = false;
            for (std::size_t attempt = 0; attempt < shares.size() && !sent; attempt++) {
                const pid_t child = start(arguments, tmp, directory.path());
                await(child, [&] { return !staged().empty(); }, "the driver did not stage its new rows");
                std::this_thread::sleep_for(std::chrono::duration_cast<std::chrono::microseconds>(span * shares[attempt]));
                require(kill(child, SIGSTOP) == 0, "cannot stop the driver");
                int status = 0;
                require(waitpid(child, &status, WUNTRACED) == child, "cannot wait for the driver to stop");
                sent = WIFSTOPPED(status) && !staged().empty() && read_file(table) == original;
                if (sent) {
                    require(kill(child, SIGINT) == 0, "cannot signal the driver");
                }
                if (WIFSTOPPED(status)) {
                    require(kill(child, SIGCONT) == 0, "cannot resume the driver");
                    status = finish(child, "the driver did not finish its change");
                }
                if (!sent) {
                    require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "the driver failed during its change");
                    std::ofstream{table, std::ios::binary | std::ios::trunc} << original;
                    continue;
                }
                require(WIFSIGNALED(status) && WTERMSIG(status) == SIGINT, (what + " did not end the driver").c_str());
                require(read_file(table) == original, (what + " still changed the table, or the statement after it ran").c_str());
                require(fs::is_empty(tmp) && names(data / "d") == tables, (what + " left a file behind").c_str());
                require(read_file(directory.path() / "err.txt").find("interrupted") != std::string::npos, (what + " was not reported").c_str());
            }
            require(sent, ("no attempt stopped the driver before " + statement).c_str());
        }
    }
}

}

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: rqe_driver_interrupt_test DRIVER\n";
        return 2;
    }
    driver = argv[1];
    return rqe::test::run_tests({
        {"signals stop commands and remove their runs", test_signals_stop_commands_and_remove_their_runs},
        {"signals stop statements and keep their tables", test_signals_stop_statements_and_keep_their_tables},
        {"signals end a waiting shell at once", test_signals_end_a_waiting_shell_at_once},
        {"one signal ends a stalled output", test_one_signal_ends_a_stalled_output},
        {"interrupted results repeat nothing", test_interrupted_results_repeat_nothing},
        {"one signal ends a stalled input", test_one_signal_ends_a_stalled_input},
        {"one signal ends a blocked terminal read", test_one_signal_ends_a_blocked_terminal_read},
        {"many descriptors change nothing", test_many_descriptors_change_nothing},
        {"one Ctrl-C cancels what a terminal waits for", test_one_ctrl_c_cancels_what_a_terminal_waits_for},
        {"a session goes on after an interrupted result", test_a_session_goes_on_after_an_interrupted_result},
        {"signals wait for a started append", test_signals_wait_for_a_started_append},
        {"signals before a change leave the table", test_signals_before_a_change_leave_the_table},
    });
}
