#ifndef RQE_SQL_SHELL_HPP
#define RQE_SQL_SHELL_HPP

#include "rqe/sql/line_editor.hpp"
#include "rqe/sql/session.hpp"

#include <iosfwd>
#include <string>
#include <vector>

namespace rqe::sql {

struct ShellOptions {
    SessionOptions session;
    // Statements given with -c, run before any script and then the shell exits.
    std::vector<std::string> commands;
    // Script files given with -f, run in order and then the shell exits.
    std::vector<std::string> scripts;
    // Whether to show prompts and keep going after an error, as a terminal user expects.
    bool interactive = false;
    // Whether to print measurements after each statement, as .stats on does, and whether to color them for a terminal.
    bool stats = false;
    bool color = false;
    // Reads interactive lines with editing and history, and without it the shell prints its prompt and reads plain lines.
    LineReader read_line;
    // The output terminal supports screen clearing and cursor positioning.
    bool can_clear_screen = false;
};

// Reads statements ending in ';' and dot-commands such as .help and .tables, runs them, and prints messages and results.
// Returns 0 when every statement succeeded, and 1 when one failed, which ends a script or -c run at the failing statement.
// An interrupt stops the statement it reaches, and the shell then returns 1 with the interrupt still pending.
// Only Ctrl-C in an interactive session is forgotten instead, so it cancels just that statement.
int run_shell(const ShellOptions& options, std::istream& in, std::ostream& out, std::ostream& err);

}

#endif
