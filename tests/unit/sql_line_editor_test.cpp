#include "rqe/sql/line_editor.hpp"
#include "common/test_helpers.hpp"

#include <string>

namespace {

using rqe::sql::LineEditor;
using rqe::test::require;

// Feeds every byte of the keys, returning the status after the last.
LineEditor::Status type(LineEditor& editor, const std::string& keys) {
    LineEditor::Status status = LineEditor::Status::Editing;
    for (const char c : keys) {
        status = editor.feed(static_cast<unsigned char>(c));
    }
    return status;
}

const std::string left = "\x1B[D";
const std::string right = "\x1B[C";
const std::string up = "\x1B[A";
const std::string down = "\x1B[B";

void test_typing_and_cursor_keys() {
    LineEditor editor;
    editor.start("rqe> ");
    require(type(editor, "abcd") == LineEditor::Status::Editing && editor.text() == "abcd", "typed text was not kept");
    // Arrow keys move the cursor instead of inserting their escape sequences.
    type(editor, left + left + "X");
    require(editor.text() == "abXcd" && editor.cursor() == 3, "left arrow did not move the cursor");
    type(editor, right + "Y");
    require(editor.text() == "abXcYd", "right arrow did not move the cursor");
    type(editor, "\x1BOD\x1BOD" "Z");
    require(editor.text() == "abXZcYd", "the application form of the arrow keys did not work");
    type(editor, "\x1B[H" "<" "\x1B[F" ">");
    require(editor.text() == "<abXZcYd>", "Home and End did not move the cursor");
    type(editor, std::string{"\x01"} + "[" + "\x05" + "]");
    require(editor.text() == "[<abXZcYd>]", "Ctrl-A and Ctrl-E did not move the cursor");
    type(editor, "\x1B[5~\x1B[24~");
    require(editor.text() == "[<abXZcYd>]", "an unknown key inserted characters");
    require(type(editor, "\r") == LineEditor::Status::Done, "Enter did not finish the line");
}

void test_deleting() {
    LineEditor editor;
    editor.start("> ");
    type(editor, "hello world");
    type(editor, "\x7F");
    require(editor.text() == "hello worl", "Backspace did not delete the last character");
    type(editor, "\x01" "\x1B[3~");
    require(editor.text() == "ello worl", "Delete did not remove the character under the cursor");
    type(editor, "\x04");
    require(editor.text() == "llo worl", "Ctrl-D did not delete the character under the cursor");
    type(editor, "\x05" "\x17");
    require(editor.text() == "llo ", "Ctrl-W did not delete the word before the cursor");
    type(editor, "\x02\x02" "\x0B");
    require(editor.text() == "ll", "Ctrl-K did not delete to the end");
    type(editor, "\x15");
    require(editor.text().empty() && editor.cursor() == 0, "Ctrl-U did not delete to the start");
    require(type(editor, "\x04") == LineEditor::Status::EndOfInput, "Ctrl-D on an empty line did not end the input");
    editor.start("> ");
    require(type(editor, "abc\x03") == LineEditor::Status::Interrupted, "Ctrl-C did not interrupt the line");
}

void test_words_and_utf8() {
    LineEditor editor;
    editor.start("> ");
    type(editor, "SELECT name FROM t");
    type(editor, "\x1B" "b");
    require(editor.cursor() == 17, "Alt-B did not move to the start of the word");
    type(editor, "\x1B[1;5D");
    require(editor.cursor() == 12, "Ctrl-Left did not move back a word");
    type(editor, "\x1B" "f");
    require(editor.cursor() == 16, "Alt-F did not move to the end of the word");
    // A two-byte character moves, deletes, and takes a column as one character.
    editor.start("> ");
    type(editor, "caf\xC3\xA9!");
    type(editor, left + left + "x");
    require(editor.text() == "cafx\xC3\xA9!", "left arrow split a UTF-8 character");
    type(editor, right + "\x7F");
    require(editor.text() == "cafx!", "Backspace did not delete a whole UTF-8 character");
    editor.start("> ");
    type(editor, "\xC3\xA9" "a" + left);
    require(editor.render(80) == "\r> \xC3\xA9" "a\x1B[0K\r\x1B[3C", "a UTF-8 character took more than one column");
}

void test_history() {
    LineEditor editor;
    editor.remember("SELECT 1;");
    editor.remember("SELECT 2;");
    editor.remember("SELECT 2;");
    editor.remember("   ");
    editor.start("> ");
    type(editor, "draft");
    type(editor, up);
    require(editor.text() == "SELECT 2;" && editor.cursor() == 9, "up did not recall the newest line");
    type(editor, up + up);
    require(editor.text() == "SELECT 1;", "up did not stop at the oldest line, or kept a blank or repeated one");
    type(editor, down);
    require(editor.text() == "SELECT 2;", "down did not move to a newer line");
    type(editor, down);
    require(editor.text() == "draft", "down past the newest line did not restore the line being typed");
    type(editor, "\x10" "X");
    require(editor.text() == "SELECT 2;X", "Ctrl-P did not recall history");
    // Editing a recalled line changes only the line, not the history.
    editor.start("> ");
    type(editor, "\x10");
    require(editor.text() == "SELECT 2;", "editing a recalled line changed the history");
    type(editor, "\x0E");
    require(editor.text().empty(), "Ctrl-N did not return to the empty line");
}

void test_render() {
    LineEditor editor;
    editor.start("rqe> ");
    type(editor, "abc" + left + left);
    require(editor.render(80) == "\rrqe> abc\x1B[0K\r\x1B[6C", "the line was not drawn with the cursor after the prompt");
    // A line wider than the terminal scrolls so the cursor stays in view.
    editor.start("p> ");
    type(editor, "abcdefghij");
    require(editor.render(10) == "\rp> efghij\x1B[0K\r\x1B[9C", "a long line did not scroll to keep the cursor in view");
    type(editor, "\x01");
    require(editor.render(10) == "\rp> abcdef\x1B[0K\r\x1B[3C", "a long line did not scroll back to its start");
    editor.start("p> ", true);
    type(editor, "abcdefghij" + left);
    require(editor.render(10) == "\r\x1b[32mp> \x1b[0mdefghi\x1B[0K\r\x1B[9C",
            "prompt color changed the visible text or cursor position");
}

}

int main() {
    return rqe::test::run_tests({
        {"typing and cursor keys", test_typing_and_cursor_keys},
        {"deleting", test_deleting},
        {"words and UTF-8", test_words_and_utf8},
        {"history", test_history},
        {"render", test_render},
    });
}
