#ifndef RQE_SQL_LINE_EDITOR_HPP
#define RQE_SQL_LINE_EDITOR_HPP

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace rqe::sql {

// A line typed at a terminal, or an interrupted one when Ctrl-C abandons what was typed so far.
struct TypedLine {
    std::string text;
    bool interrupted = false;
};

// Reads one line after showing a prompt, or gives nothing at the end of input.
using LineReader = std::function<std::optional<TypedLine>(const std::string& prompt)>;

std::string format_prompt(std::string prompt, bool color);

// Edits one line from the bytes a terminal sends for each key, keeping the lines entered before as history.
// Left and right move the cursor, up and down recall history, and the usual Emacs keys work, all over UTF-8 text.
class LineEditor {
public:
    enum class Status { Editing, Done, EndOfInput, Interrupted };

    // Starts a new line after a prompt, which takes its own width on the screen.
    void start(std::string prompt, bool color = false);

    // Takes one byte, where an escape sequence such as an arrow key spans several calls.
    Status feed(unsigned char byte);

    [[nodiscard]] const std::string& text() const noexcept;
    [[nodiscard]] std::size_t cursor() const noexcept;

    // Adds an entered line to the history, unless it is blank or repeats the newest entry.
    void remember(const std::string& line);

    // The bytes that redraw the prompt and line on a terminal this many columns wide, scrolling so the cursor stays in view.
    [[nodiscard]] std::string render(std::size_t columns) const;

private:
    void insert(unsigned char byte);
    void escape(const std::string& sequence);
    void recall(bool older);
    [[nodiscard]] std::size_t previous(std::size_t offset) const;
    [[nodiscard]] std::size_t next(std::size_t offset) const;
    [[nodiscard]] std::size_t word_start() const;
    [[nodiscard]] std::size_t word_end() const;

    std::string prompt_;
    std::size_t prompt_width_ = 0;
    std::string text_;
    std::size_t cursor_ = 0;
    std::string pending_;
    std::vector<std::string> history_;
    std::size_t recalled_ = 0;
    std::string draft_;
};

// A reader that edits lines with LineEditor when standard input and output are both terminals, or an empty one otherwise.
[[nodiscard]] LineReader terminal_line_reader(bool color = false);

}

#endif
