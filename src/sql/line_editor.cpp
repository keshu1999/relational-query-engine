#include "rqe/sql/line_editor.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#if !defined(_WIN32)
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace rqe::sql {

namespace {

constexpr std::size_t history_limit = 1000;

bool continuation(unsigned char byte) noexcept {
    return (byte & 0xC0) == 0x80;
}

bool word_byte(unsigned char byte) noexcept {
    return std::isalnum(byte) != 0 || byte == '_' || byte >= 0x80;
}

// Characters, not bytes, take a column each, so a UTF-8 character's continuation bytes add no width.
std::size_t columns_of(const std::string& text, std::size_t begin, std::size_t end) {
    std::size_t columns = 0;
    for (std::size_t i = begin; i < end; i++) {
        columns += continuation(static_cast<unsigned char>(text[i])) ? 0 : 1;
    }
    return columns;
}

// The byte offset after the first count characters from begin.
std::size_t advance(const std::string& text, std::size_t begin, std::size_t count) {
    std::size_t i = begin;
    while (i < text.size() && count > 0) {
        i++;
        while (i < text.size() && continuation(static_cast<unsigned char>(text[i]))) {
            i++;
        }
        count--;
    }
    return i;
}

}

std::string format_prompt(std::string prompt, bool color) {
    if (color) {
        return "\x1b[32m" + prompt + "\x1b[0m";
    }
    return prompt;
}

void LineEditor::start(std::string prompt, bool color) {
    prompt_width_ = columns_of(prompt, 0, prompt.size());
    prompt_ = format_prompt(std::move(prompt), color);
    text_.clear();
    cursor_ = 0;
    pending_.clear();
    recalled_ = history_.size();
    draft_.clear();
}

const std::string& LineEditor::text() const noexcept {
    return text_;
}

std::size_t LineEditor::cursor() const noexcept {
    return cursor_;
}

LineEditor::Status LineEditor::feed(unsigned char byte) {
    if (!pending_.empty()) {
        pending_.push_back(static_cast<char>(byte));
        // ESC [ or ESC O opens a sequence that a byte from @ to ~ ends, and ESC with any other byte is an Alt key.
        const bool opened = pending_[1] == '[' || pending_[1] == 'O';
        if (pending_.size() == 2 && opened) {
            return Status::Editing;
        }
        if (!opened || (byte >= 0x40 && byte <= 0x7E) || pending_.size() > 16) {
            const std::string sequence = pending_.substr(1);
            pending_.clear();
            escape(sequence);
        }
        return Status::Editing;
    }
    switch (byte) {
        case 0x1B:
            pending_ = "\x1B";
            break;
        case '\r':
        case '\n':
            return Status::Done;
        case 0x03:
            return Status::Interrupted;
        case 0x04:
            if (text_.empty()) {
                return Status::EndOfInput;
            }
            text_.erase(cursor_, next(cursor_) - cursor_);
            break;
        case 0x7F:
        case 0x08:
            if (cursor_ > 0) {
                const std::size_t begin = previous(cursor_);
                text_.erase(begin, cursor_ - begin);
                cursor_ = begin;
            }
            break;
        case 0x01:
            cursor_ = 0;
            break;
        case 0x05:
            cursor_ = text_.size();
            break;
        case 0x02:
            cursor_ = previous(cursor_);
            break;
        case 0x06:
            cursor_ = next(cursor_);
            break;
        case 0x10:
            recall(true);
            break;
        case 0x0E:
            recall(false);
            break;
        case 0x0B:
            text_.erase(cursor_);
            break;
        case 0x15:
            text_.erase(0, cursor_);
            cursor_ = 0;
            break;
        case 0x17: {
            const std::size_t begin = word_start();
            text_.erase(begin, cursor_ - begin);
            cursor_ = begin;
            break;
        }
        case '\t':
            insert(' ');
            break;
        default:
            if (byte >= 0x20) {
                insert(byte);
            }
            break;
    }
    return Status::Editing;
}

void LineEditor::insert(unsigned char byte) {
    text_.insert(text_.begin() + static_cast<std::ptrdiff_t>(cursor_), static_cast<char>(byte));
    cursor_++;
}

// Arrow, Home, End, and Delete keys in both the normal and application forms terminals send, and word moves.
void LineEditor::escape(const std::string& sequence) {
    const std::string body = sequence.size() > 1 ? sequence.substr(1) : "";
    if (body == "A") {
        recall(true);
    } else if (body == "B") {
        recall(false);
    } else if (body == "C") {
        cursor_ = next(cursor_);
    } else if (body == "D") {
        cursor_ = previous(cursor_);
    } else if (body == "H" || body == "1~" || body == "7~") {
        cursor_ = 0;
    } else if (body == "F" || body == "4~" || body == "8~") {
        cursor_ = text_.size();
    } else if (body == "3~") {
        text_.erase(cursor_, next(cursor_) - cursor_);
    } else if (sequence == "b" || body == "1;5D" || body == "1;3D") {
        cursor_ = word_start();
    } else if (sequence == "f" || body == "1;5C" || body == "1;3C") {
        cursor_ = word_end();
    }
}

void LineEditor::recall(bool older) {
    if (older ? recalled_ == 0 : recalled_ >= history_.size()) {
        return;
    }
    if (older && recalled_ == history_.size()) {
        draft_ = text_;
    }
    if (older) {
        recalled_--;
    } else {
        recalled_++;
    }
    text_ = recalled_ == history_.size() ? draft_ : history_[recalled_];
    cursor_ = text_.size();
}

std::size_t LineEditor::previous(std::size_t offset) const {
    while (offset > 0) {
        offset--;
        if (!continuation(static_cast<unsigned char>(text_[offset]))) {
            break;
        }
    }
    return offset;
}

std::size_t LineEditor::next(std::size_t offset) const {
    return advance(text_, offset, 1);
}

std::size_t LineEditor::word_start() const {
    std::size_t i = cursor_;
    while (i > 0 && !word_byte(static_cast<unsigned char>(text_[i - 1]))) {
        i--;
    }
    while (i > 0 && word_byte(static_cast<unsigned char>(text_[i - 1]))) {
        i--;
    }
    return i;
}

std::size_t LineEditor::word_end() const {
    std::size_t i = cursor_;
    while (i < text_.size() && !word_byte(static_cast<unsigned char>(text_[i]))) {
        i++;
    }
    while (i < text_.size() && word_byte(static_cast<unsigned char>(text_[i]))) {
        i++;
    }
    return i;
}

void LineEditor::remember(const std::string& line) {
    if (line.find_first_not_of(" \t") == std::string::npos || (!history_.empty() && history_.back() == line)) {
        return;
    }
    history_.push_back(line);
    if (history_.size() > history_limit) {
        history_.erase(history_.begin());
    }
    recalled_ = history_.size();
}

std::string LineEditor::render(std::size_t columns) const {
    const std::size_t room = columns > prompt_width_ + 1 ? columns - prompt_width_ - 1 : 1;
    const std::size_t before = columns_of(text_, 0, cursor_);
    const std::size_t total = columns_of(text_, 0, text_.size());
    // The visible part starts late enough to show the cursor and ends where the terminal does.
    const std::size_t first = before > room ? before - room : 0;
    const std::size_t shown = std::min(total - first, room);
    const std::size_t begin = advance(text_, 0, first);
    const std::size_t end = advance(text_, begin, shown);
    std::string out = "\r" + prompt_ + text_.substr(begin, end - begin) + "\x1B[0K\r";
    const std::size_t column = prompt_width_ + before - first;
    if (column > 0) {
        out += "\x1B[" + std::to_string(column) + "C";
    }
    return out;
}

#if defined(_WIN32)

LineReader terminal_line_reader(bool) {
    return {};
}

#else

namespace {

// Puts the terminal into byte-at-a-time input without echo while one line is typed, and restores it afterwards.
// Restoring waits for output but keeps unread input, so lines pasted in one go all arrive.
class RawMode {
public:
    RawMode() {
        if (tcgetattr(STDIN_FILENO, &saved_) != 0) {
            return;
        }
        termios raw = saved_;
        raw.c_iflag &= ~static_cast<tcflag_t>(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
        raw.c_cflag |= CS8;
        raw.c_lflag &= ~static_cast<tcflag_t>(ECHO | ICANON | IEXTEN | ISIG);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        active_ = tcsetattr(STDIN_FILENO, TCSADRAIN, &raw) == 0;
    }

    RawMode(const RawMode&) = delete;
    RawMode& operator=(const RawMode&) = delete;

    ~RawMode() {
        if (active_) {
            (void)tcsetattr(STDIN_FILENO, TCSADRAIN, &saved_);
        }
    }

    [[nodiscard]] bool active() const noexcept {
        return active_;
    }

private:
    termios saved_{};
    bool active_ = false;
};

void put(const std::string& text) {
    std::size_t done = 0;
    while (done < text.size()) {
        const ssize_t written = ::write(STDOUT_FILENO, text.data() + done, text.size() - done);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return;
        }
        done += static_cast<std::size_t>(written);
    }
}

std::size_t terminal_columns() {
    winsize size{};
    return ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 ? size.ws_col : 80;
}

}

LineReader terminal_line_reader(bool color) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        return {};
    }
    auto editor = std::make_shared<LineEditor>();
    return [editor, color](const std::string& prompt) -> std::optional<TypedLine> {
        std::cout.flush();
        const RawMode raw;
        if (!raw.active()) {
            std::cout << format_prompt(prompt, color) << std::flush;
            std::string line;
            if (std::getline(std::cin, line)) {
                return TypedLine{line, false};
            }
            // A failed read, as when memory runs out or the terminal fails, is not the end of the input.
            if (std::cin.bad() || std::ferror(stdin)) {
                throw std::runtime_error("the terminal input could not be read");
            }
            return std::nullopt;
        }
        editor->start(prompt, color);
        put(editor->render(terminal_columns()));
        while (true) {
            unsigned char byte = 0;
            const ssize_t got = ::read(STDIN_FILENO, &byte, 1);
            if (got < 0 && errno == EINTR) {
                continue;
            }
            if (got <= 0) {
                return std::nullopt;
            }
            switch (editor->feed(byte)) {
                case LineEditor::Status::Editing:
                    put(editor->render(terminal_columns()));
                    break;
                case LineEditor::Status::Done:
                    put(editor->render(terminal_columns()) + "\r\n");
                    editor->remember(editor->text());
                    return TypedLine{editor->text(), false};
                case LineEditor::Status::EndOfInput:
                    return std::nullopt;
                case LineEditor::Status::Interrupted:
                    put("^C\r\n");
                    return TypedLine{"", true};
            }
        }
    };
}

#endif

}
