#include "rqe/sql/shell.hpp"
#include "rqe/sql/checked_file.hpp"
#include "rqe/sql/csv_schema.hpp"
#include "rqe/sql/expression.hpp"
#include "rqe/sql/parser.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/storage/csv.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <type_traits>

namespace rqe::sql {

namespace {

constexpr const char* help_text =
    "Statements end with ';' and may span lines. Examples:\n"
    "  CREATE DATABASE school;  USE school;  SHOW DATABASES;  SHOW TABLES;  DESCRIBE students;\n"
    "  CREATE TABLE students (id INTEGER PRIMARY KEY, name TEXT NOT NULL, gpa DOUBLE);\n"
    "  CREATE TABLE grades FROM 'grades.csv';   -- column names from the header, types inferred\n"
    "  INSERT INTO students VALUES (1, 'Ann', 3.5), (2, 'Bo', NULL);\n"
    "  SELECT s.name, COUNT(*) AS courses FROM students s JOIN grades g ON s.id = g.id\n"
    "    WHERE g.grade IN ('A', 'B') GROUP BY s.name HAVING COUNT(*) > 1 ORDER BY courses DESC LIMIT 10;\n"
    "  UPDATE students SET gpa = gpa + 0.1 WHERE name LIKE 'A%';  DELETE FROM students WHERE gpa IS NULL;\n"
    "  SELECT * FROM students INTO 'students_copy.csv';\n"
    "Commands:\n"
    "  .help                 show this text\n"
    "  .clear                clear screen on supported interactive terminals\n"
    "  .databases, .tables   list databases, or tables in the current database\n"
    "  .schema TABLE         show a table's columns\n"
    "  .import FILE TABLE    create TABLE from a CSV or TSV file, inferring its types\n"
    "  .read FILE            run the statements in FILE\n"
    "  .mode table|csv|tsv   how results print\n"
    "  .output FILE|stdout   send results to a new CSV or TSV file, or back to the terminal\n"
    "  .timer on|off         show how long each statement took\n"
    "  .stats on|off         show rows, comparisons, I/O, memory, sorts and hash joins after each statement\n"
    "  .witness on|off       verify each operator's result while it runs (default on)\n"
    "  .join merge|hash      join by sorting both inputs, or by hashing (default merge)\n"
    "  .memory BYTES         the memory budget for each statement\n"
    "  .quit                 leave the shell\n";

std::string trim(const std::string& text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return "";
    }
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

// Splits a command at spaces, where a word in single or double quotes may hold spaces.
std::vector<std::string> words(const std::string& text) {
    std::vector<std::string> result;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) {
            i++;
        }
        if (i == text.size()) {
            break;
        }
        std::string word;
        if (text[i] == '\'' || text[i] == '"') {
            const char quote = text[i++];
            while (i < text.size() && text[i] != quote) {
                word.push_back(text[i++]);
            }
            if (i == text.size()) {
                throw std::invalid_argument("unterminated quote in command");
            }
            i++;
        } else {
            while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i]))) {
                word.push_back(text[i++]);
            }
        }
        result.push_back(std::move(word));
    }
    return result;
}

enum class Mode { Table, Csv, Tsv };

// A stream buffer that writes straight to a C file, so a file created exclusively is written through that same handle.
// A short write makes the stream bad, and a failed flush makes its flush fail.
class FileWriteBuffer final : public std::streambuf {
public:
    FileWriteBuffer() = default;
    FileWriteBuffer(const FileWriteBuffer&) = delete;
    FileWriteBuffer& operator=(const FileWriteBuffer&) = delete;
    ~FileWriteBuffer() override {
        if (file_) {
            std::fclose(file_);
        }
    }

    void attach(std::FILE* file) noexcept {
        file_ = file;
    }

protected:
    int_type overflow(int_type c) override {
        if (traits_type::eq_int_type(c, traits_type::eof())) {
            return traits_type::not_eof(c);
        }
        return std::fputc(c, file_) == EOF ? traits_type::eof() : c;
    }

    std::streamsize xsputn(const char* data, std::streamsize size) override {
        return static_cast<std::streamsize>(std::fwrite(data, 1, static_cast<std::size_t>(size), file_));
    }

    int sync() override {
        return std::fflush(file_) == 0 ? 0 : -1;
    }

private:
    std::FILE* file_ = nullptr;
};

// The file that .output sends results to, with the stream that writes it.
struct OutputFile {
    FileWriteBuffer buffer;
    std::ostream stream{&buffer};
};

// Runs an output step whose failure must not fail anything else, returning false when it throws.
// A step that returns whether it wrote, as one checking its stream's state, also returns false when it did not.
// Prompts, confirmations, measurements, and warnings use it, while a failed write of a query's rows still fails the query.
template <class Step>
bool best_effort(const Step& step) noexcept {
    try {
        if constexpr (std::is_void_v<std::invoke_result_t<const Step&>>) {
            step();
            return true;
        } else {
            return step();
        }
    } catch (...) {
        return false;
    }
}

class Shell {
public:
    Shell(const ShellOptions& options, std::ostream& out, std::ostream& err)
        : session_(options.session), interactive_(options.interactive), out_(out), err_(err), stats_(options.stats),
          color_(options.color), read_line_(options.read_line), can_clear_screen_(options.can_clear_screen) {}

    // Runs one source of input, returning false when an error should stop the shell.
    bool run(std::istream& in) {
        std::string buffer;
        std::string line;
        while (true) {
            const std::string shown = interactive_ ? prompt(!buffer.empty()) : std::string{};
            if (interactive_ && read_line_) {
                // Ctrl-C abandons the statement typed so far, as a terminal user expects.
                auto typed = read_line_(shown);
                if (!typed) {
                    break;
                }
                if (typed->interrupted) {
                    buffer.clear();
                    continue;
                }
                line = std::move(typed->text);
            } else {
                // A prompt that cannot be formatted, as when memory runs out, falls back to the plain one.
                if (interactive_ && !best_effort([&] { out_ << format_prompt(shown, color_) << std::flush; })) {
                    best_effort([&] { out_ << shown << std::flush; });
                }
                if (!std::getline(in, line)) {
                    // An interrupt that ends a script's wait for more text also makes the read fail, and it is reported as an interrupt.
                    check_interrupt();
                    // A read that fails, as when memory runs out, is not the end of the input, so the rest is never silently skipped.
                    // Standard input reads through C's stdin, whose error flag records a failed read the stream reports as an end.
                    if (in.bad() || (&in == &std::cin && std::ferror(stdin))) {
                        err_ << "Error: the input could not be read to its end\n";
                        return false;
                    }
                    break;
                }
            }
            // Looking for a dot-command copies nothing, since failing here for lack of memory would report a script as failed after its change finished.
            const auto first = line.find_first_not_of(" \t\r\n");
            if (buffer.empty() && first != std::string::npos && line[first] == '.') {
                if (stops(command(trim(line)))) {
                    return false;
                }
                if (quit_) {
                    return true;
                }
                continue;
            }
            buffer += line + "\n";
            if (ends_statement(buffer)) {
                const bool ok = statements(buffer);
                buffer.clear();
                if (stops(ok)) {
                    return false;
                }
            }
        }
        // The line break after the last prompt is decoration, so failing to write it never fails statements that already ran.
        if (interactive_) {
            best_effort([&] { out_ << '\n'; });
        }
        // Text left after the last statement is checked without copying it, since failing here for lack of memory would report a finished change as failed.
        return !stops(buffer.find_first_not_of(" \t\r\n") == std::string::npos || statements(buffer));
    }

    // Whether a statement or command ends this input, as an error does in a script and a pending interrupt always does.
    // Ctrl-C at a terminal cancels only what it interrupted, so it is forgotten there and the session goes on.
    // A write that Ctrl-C cut short leaves its stream bad, so the streams are cleared for the statements that follow.
    // An interrupt that comes as a statement finishes fails nothing, so a warning says why the input stops.
    bool stops(bool ok) noexcept {
        if (interactive_ && pending_interrupt() == SIGINT) {
            clear_interrupt();
            out_.clear();
            err_.clear();
        }
        if (ok && pending_interrupt() != 0) {
            warn("the statement finished, but an interrupt stopped the input after it");
        }
        return pending_interrupt() != 0 || (!ok && !interactive_);
    }

    // Runs a script as one command of this input, so Ctrl-C at a terminal ends the script, even while it waits for more text, and not the session.
    // The shell is interactive again however the script ends.
    bool run_script(std::istream& script) {
        const InterruptScope interruptible;
        struct Restore {
            bool& setting;
            const bool saved = setting;
            ~Restore() {
                setting = saved;
            }
        };
        const Restore restore{interactive_};
        interactive_ = false;
        return run(script);
    }

    // Signals wait for a check while the statements run, so one that is interrupted unwinds and removes its files.
    bool statements(const std::string& text) {
        const InterruptScope interruptible;
        try {
            for (const auto& statement : parse_statements(text)) {
                check_interrupt();
                const auto start = std::chrono::steady_clock::now();
                StatementResult result = session_.execute(statement);
                if (result.plan) {
                    ExecutionContext context = session_.make_context();
                    const std::uint64_t rows = show(*result.plan, result.into, context);
                    measure(start, &context, rows);
                } else {
                    confirm([&](std::ostream& out) { out << result.message << '\n'; });
                    measure(start, nullptr, std::nullopt);
                }
            }
            return true;
        } catch (const std::bad_alloc&) {
            err_ << "Error: out of memory under a budget of " << session_.options().memory_bytes
                 << " bytes, so raise it with .memory BYTES\n";
            return false;
        } catch (const std::exception& error) {
            err_ << "Error: " << error.what() << '\n';
            return false;
        }
    }

    bool quit() const noexcept {
        return quit_;
    }

    // Prints the time and measurements of a statement that already finished, so a failure here never reports the statement as failed.
    // The plans the session ran while planning or changing a table count with the plan of the shown rows, if there was one.
    void measure(std::chrono::steady_clock::time_point start, const ExecutionContext* shown, std::optional<std::uint64_t> rows) noexcept {
        const bool written = best_effort([&] {
            const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
            bool wrote = false;
            if (timer_) {
                out_ << (color_ ? "\x1b[35m" : "") << "Time: " << elapsed.count() << " ms" << (color_ ? "\x1b[0m" : "") << '\n';
                wrote = true;
            }
            if (stats_) {
                StatsReport report;
                report.stats = session_.statement_stats();
                if (shown) {
                    report.stats.add(*shown);
                }
                if (report.stats.plans > 0) {
                    report.rows_returned = rows;
                    report.budget_bytes = session_.options().memory_bytes;
                    report.milliseconds = elapsed.count();
                    out_ << format_stats(report, color_);
                    wrote = true;
                }
            }
            // A stream that does not throw reports a failed write only through its state, which is checked here.
            return !wrote || static_cast<bool>(out_.flush());
        });
        if (!written) {
            warn("the statement finished, but its measurements could not be shown");
        }
    }

    // Writes the confirmation of a statement that already finished, so a failure here never reports the statement as failed.
    // A stream that throws, as when its caller enables exceptions, is caught too, and only a warning is attempted.
    template <class Write>
    void confirm(const Write& write) noexcept {
        const bool written = best_effort([&] {
            write(out_);
            return static_cast<bool>(out_.flush());
        });
        if (!written) {
            warn("the statement finished, but its confirmation could not be written");
        }
    }

    // Writes a warning, ignoring a failure to write it, since nothing is left to report that to.
    void warn(const char* text) noexcept {
        best_effort([&] { err_ << "Warning: " << text << '\n'; });
    }

private:
    // Names the database, or shows that a statement continues.
    // It falls back to a plain prompt when memory runs out, so a statement that finished is never followed by an error.
    std::string prompt(bool continuing) const noexcept {
        try {
            if (continuing) {
                return "   ...> ";
            }
            return session_.database().empty() ? "rqe> " : "rqe(" + session_.database() + ")> ";
        } catch (...) {
            return "> ";
        }
    }

    // Prints or saves a plan's rows and returns how many there were.
    std::uint64_t show(const Plan& plan, const std::string& into, ExecutionContext& context) {
        if (!into.empty()) {
            if (std::filesystem::exists(into)) {
                throw std::invalid_argument(into + " already exists, and results never replace a file");
            }
            CsvOptions options;
            options.delimiter = delimiter_for(into);
            const auto rows = write_csv(plan, into, context, options, session_.buffer_bytes());
            // The file is already published, so its confirmation is written like that of a change.
            confirm([&](std::ostream& out) { out << rows << " row" << (rows == 1 ? "" : "s") << " written to " << into << ".\n"; });
            return rows;
        }
        if (file_) {
            CsvOptions options;
            options.delimiter = file_delimiter_;
            return write_csv(plan, file_->stream, context, options, session_.buffer_bytes());
        }
        if (mode_ != Mode::Table) {
            CsvOptions options;
            options.delimiter = mode_ == Mode::Csv ? ',' : '\t';
            return write_csv(plan, out_, context, options, session_.buffer_bytes());
        }
        return table(plan, context);
    }

    // Column widths come from the header and the first rows, and later rows only widen their own lines.
    std::uint64_t table(const Plan& plan, ExecutionContext& context) {
        const Schema& schema = plan.schema();
        const std::size_t width = schema.column_count();
        std::vector<std::size_t> widths(width);
        for (std::size_t i = 0; i < width; i++) {
            widths[i] = schema.column(i).name.size();
        }
        auto iterator = plan.make_iterator(context);
        iterator->open();
        std::vector<std::vector<std::string>> pending;
        std::uint64_t count = 0;
        Row row;
        bool more = true;
        const auto text_of = [&](const Row& source) {
            std::vector<std::string> cells;
            for (std::size_t i = 0; i < width; i++) {
                cells.push_back(display_text(source.value(i)));
            }
            return cells;
        };
        try {
            while (pending.size() < 200 && (more = iterator->next(row))) {
                pending.push_back(text_of(row));
                for (std::size_t i = 0; i < width; i++) {
                    widths[i] = std::max(widths[i], pending.back()[i].size());
                }
            }
            const auto print = [&](const std::vector<std::string>& cells) {
                for (std::size_t i = 0; i < width; i++) {
                    out_ << (i ? " | " : "") << cells[i] << std::string(widths[i] - std::min(widths[i], cells[i].size()), ' ');
                }
                out_ << '\n';
                count++;
            };
            std::vector<std::string> header;
            for (std::size_t i = 0; i < width; i++) {
                header.push_back(schema.column(i).name);
            }
            print(header);
            for (std::size_t i = 0; i < width; i++) {
                out_ << (i ? "-+-" : "") << std::string(widths[i], '-');
            }
            out_ << '\n';
            count = 0;
            for (const auto& cells : pending) {
                print(cells);
            }
            // Every row after the first 200 checks for a pending interrupt, so a long result stops soon after Ctrl-C.
            while (more && iterator->next(row)) {
                check_interrupt();
                print(text_of(row));
            }
        } catch (...) {
            try {
                iterator->close();
            } catch (...) {
            }
            throw;
        }
        iterator->close();
        out_ << "(" << count << " row" << (count == 1 ? "" : "s") << ")\n";
        // A stream reports a failed write only through its state, so rows that could not be written make the query fail.
        // An output that stopped waiting for its reader because of an interrupt reports the interrupt.
        if (!out_.flush()) {
            check_interrupt();
            throw std::runtime_error("the results could not be written to the output");
        }
        return count;
    }

    bool on_off(const std::vector<std::string>& args, bool& setting) {
        if (args.size() != 2 || (args[1] != "on" && args[1] != "off")) {
            err_ << "Error: " << args[0] << " takes on or off\n";
            return false;
        }
        setting = args[1] == "on";
        return true;
    }

    bool command(const std::string& line) {
        try {
            const auto args = words(line);
            const std::string& name = args.at(0);
            if (name == ".help") {
                out_ << help_text;
            } else if (name == ".clear" && args.size() == 1) {
                if (interactive_ && can_clear_screen_) {
                    out_ << "\x1b[2J\x1b[H" << std::flush;
                }
            } else if (name == ".quit" || name == ".exit") {
                quit_ = true;
            } else if (name == ".databases") {
                return statements("SHOW DATABASES;");
            } else if (name == ".tables") {
                return statements("SHOW TABLES;");
            } else if (name == ".schema" && args.size() == 2) {
                return statements("DESCRIBE " + args[1] + ";");
            } else if (name == ".import" && args.size() == 3) {
                std::string quoted;
                for (char c : args[1]) {
                    quoted += c == '\'' ? std::string{"''"} : std::string(1, c);
                }
                return statements("CREATE TABLE " + args[2] + " FROM '" + quoted + "';");
            } else if (name == ".read" && args.size() == 2) {
                CheckedFileBuffer buffer{args[1]};
                if (!buffer.is_open()) {
                    throw std::invalid_argument("cannot open " + args[1]);
                }
                std::istream script{&buffer};
                return run_script(script);
            } else if (name == ".mode" && args.size() == 2 && (args[1] == "table" || args[1] == "csv" || args[1] == "tsv")) {
                mode_ = args[1] == "table" ? Mode::Table : args[1] == "csv" ? Mode::Csv : Mode::Tsv;
            } else if (name == ".output" && args.size() == 2) {
                if (args[1] == "stdout") {
                    file_.reset();
                    return true;
                }
                // Everything that can fail is ready before the file exists, and the old destination stays until the new one is.
                const char delimiter = delimiter_for(args[1]);
                auto output = std::make_unique<OutputFile>();
                // Creating the file exclusively decides atomically that nothing was there, and writing through that handle needs no second open.
                std::FILE* created = std::fopen(args[1].c_str(), "wbx");
                if (!created) {
                    if (std::filesystem::exists(args[1])) {
                        throw std::invalid_argument(args[1] + " already exists, and results never replace a file");
                    }
                    throw std::invalid_argument("cannot create " + args[1]);
                }
                output->buffer.attach(created);
                file_ = std::move(output);
                file_delimiter_ = delimiter;
            } else if (name == ".timer") {
                return on_off(args, timer_);
            } else if (name == ".stats") {
                return on_off(args, stats_);
            } else if (name == ".witness") {
                return on_off(args, session_.options().witnessed);
            } else if (name == ".join" && args.size() == 2 && (args[1] == "merge" || args[1] == "hash")) {
                session_.options().hash_joins = args[1] == "hash";
            } else if (name == ".memory" && args.size() == 2) {
                std::size_t bytes = 0;
                const auto [end, error] = std::from_chars(args[1].data(), args[1].data() + args[1].size(), bytes);
                if (error != std::errc{} || end != args[1].data() + args[1].size() || bytes == 0) {
                    throw std::invalid_argument(".memory needs a positive number of bytes, not '" + args[1] + "'");
                }
                session_.options().memory_bytes = bytes;
            } else {
                throw std::invalid_argument("unknown or malformed command '" + line + "', see .help");
            }
            return true;
        } catch (const std::exception& error) {
            err_ << "Error: " << error.what() << '\n';
            return false;
        }
    }

    Session session_;
    bool interactive_;
    std::ostream& out_;
    std::ostream& err_;
    Mode mode_ = Mode::Table;
    bool timer_ = false;
    bool stats_ = false;
    bool color_ = false;
    LineReader read_line_;
    bool can_clear_screen_;
    bool quit_ = false;
    std::unique_ptr<OutputFile> file_;
    // Results saved to a .tsv file are separated by tabs, as loading one expects, and other files by commas.
    char file_delimiter_ = ',';
};

}

namespace {

// Writes an error that ends the shell, ignoring a failure to write it, since nothing is left to report that to.
void report_end(std::ostream& err, const char* text, const char* detail) noexcept {
    best_effort([&] { err << "Error: " << text << detail << '\n'; });
}

int run_sources(const ShellOptions& options, std::istream& in, std::ostream& out, std::ostream& err) {
    Shell shell{options, out, err};
    for (const auto& command : options.commands) {
        // A statement may leave out its semicolon, but a dot-command would read one as part of its last word.
        const auto start = command.find_first_not_of(" \t");
        const bool dot = start != std::string::npos && command[start] == '.';
        std::istringstream text{command + (dot || ends_statement(command) ? "\n" : ";\n")};
        if (!shell.run(text)) {
            return 1;
        }
    }
    for (const auto& script : options.scripts) {
        // The checked buffer reports a failed read, such as of a directory, which a file stream would treat as an empty script.
        CheckedFileBuffer buffer{script};
        if (!buffer.is_open()) {
            err << "Error: cannot open " << script << '\n';
            return 1;
        }
        std::istream file{&buffer};
        if (!shell.run(file)) {
            return 1;
        }
    }
    if (!options.commands.empty() || !options.scripts.empty()) {
        return 0;
    }
    if (options.interactive) {
        out << "Relational query engine SQL shell. Type .help for examples, .quit to leave.\n";
    }
    return shell.run(in) ? 0 : 1;
}

}

// A failure that would otherwise escape, such as running out of memory between statements, ends the shell with status 1.
// Statements that ran before it keep their changes, as with any other error.
int run_shell(const ShellOptions& options, std::istream& in, std::ostream& out, std::ostream& err) {
    try {
        return run_sources(options, in, out, err);
    } catch (const std::bad_alloc&) {
        report_end(err, "out of memory", "");
    } catch (const std::exception& error) {
        report_end(err, "", error.what());
    } catch (...) {
        report_end(err, "an unknown failure", "");
    }
    return 1;
}

}
