#ifndef RQE_SQL_LEXER_HPP
#define RQE_SQL_LEXER_HPP

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace rqe::sql {

enum class TokenKind { Word, QuotedWord, Integer, Decimal, String, Symbol, End };

// One token and the 1-based line and column where it starts.
struct Token {
    TokenKind kind;
    std::string text;
    std::size_t line = 1;
    std::size_t column = 1;
};

// Splits SQL text into tokens, skipping whitespace, -- comments and /* */ comments, and ends with an End token.
// Words keep their spelling, so keywords are matched later without regard to case, and strings and quoted words lose their quotes.
// Throws invalid_argument naming the line and column of an unterminated string, quoted word or comment, or a character SQL does not use.
[[nodiscard]] std::vector<Token> tokenize(std::string_view text);

// "line L, column C: message", the form of every SQL syntax error.
[[nodiscard]] std::string located(const Token& token, std::string_view message);

}

#endif
