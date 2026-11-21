#include "rqe/sql/lexer.hpp"

#include <cctype>
#include <stdexcept>

namespace rqe::sql {

namespace {

bool is_word_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

bool is_word_part(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

bool is_digit(char c) {
    return std::isdigit(static_cast<unsigned char>(c)) != 0;
}

class Lexer {
public:
    explicit Lexer(std::string_view text) : text_(text) {}

    std::vector<Token> run() {
        std::vector<Token> tokens;
        while (skip_space_and_comments()) {
            tokens.push_back(next_token());
        }
        tokens.push_back(Token{TokenKind::End, "", line_, column_});
        return tokens;
    }

private:
    char peek(std::size_t ahead = 0) const {
        return position_ + ahead < text_.size() ? text_[position_ + ahead] : '\0';
    }

    char advance() {
        const char c = text_[position_++];
        if (c == '\n') {
            line_++;
            column_ = 1;
        } else {
            column_++;
        }
        return c;
    }

    [[noreturn]] void fail(std::size_t line, std::size_t column, const std::string& message) const {
        throw std::invalid_argument(located(Token{TokenKind::End, "", line, column}, message));
    }

    // Returns false at the end of the text.
    bool skip_space_and_comments() {
        while (position_ < text_.size()) {
            const char c = peek();
            if (std::isspace(static_cast<unsigned char>(c))) {
                advance();
            } else if (c == '-' && peek(1) == '-') {
                while (position_ < text_.size() && peek() != '\n') {
                    advance();
                }
            } else if (c == '/' && peek(1) == '*') {
                const std::size_t line = line_;
                const std::size_t column = column_;
                advance();
                advance();
                while (!(peek() == '*' && peek(1) == '/')) {
                    if (position_ >= text_.size()) {
                        fail(line, column, "unterminated comment");
                    }
                    advance();
                }
                advance();
                advance();
            } else {
                return true;
            }
        }
        return false;
    }

    Token next_token() {
        Token token{TokenKind::Symbol, "", line_, column_};
        const char c = peek();
        if (is_word_start(c)) {
            token.kind = TokenKind::Word;
            while (is_word_part(peek())) {
                token.text.push_back(advance());
            }
        } else if (is_digit(c) || (c == '.' && is_digit(peek(1)))) {
            number(token);
        } else if (c == '\'' || c == '"') {
            quoted(token, c);
        } else {
            symbol(token);
        }
        return token;
    }

    void number(Token& token) {
        token.kind = TokenKind::Integer;
        while (is_digit(peek())) {
            token.text.push_back(advance());
        }
        if (peek() == '.') {
            token.kind = TokenKind::Decimal;
            token.text.push_back(advance());
            while (is_digit(peek())) {
                token.text.push_back(advance());
            }
        }
        const bool exponent = (peek() == 'e' || peek() == 'E') &&
                              (is_digit(peek(1)) || ((peek(1) == '+' || peek(1) == '-') && is_digit(peek(2))));
        if (exponent) {
            token.kind = TokenKind::Decimal;
            token.text.push_back(advance());
            if (peek() == '+' || peek() == '-') {
                token.text.push_back(advance());
            }
            while (is_digit(peek())) {
                token.text.push_back(advance());
            }
        }
        if (is_word_start(peek())) {
            fail(line_, column_, "unexpected character '" + std::string(1, peek()) + "' after a number");
        }
    }

    // A doubled quote inside the text stands for one quote.
    void quoted(Token& token, char quote) {
        token.kind = quote == '\'' ? TokenKind::String : TokenKind::QuotedWord;
        advance();
        while (true) {
            if (position_ >= text_.size()) {
                fail(token.line, token.column, quote == '\'' ? "unterminated string" : "unterminated quoted name");
            }
            const char c = advance();
            if (c == quote) {
                if (peek() != quote) {
                    break;
                }
                advance();
            }
            token.text.push_back(c);
        }
        if (token.kind == TokenKind::QuotedWord && token.text.empty()) {
            fail(token.line, token.column, "empty quoted name");
        }
    }

    void symbol(Token& token) {
        const char c = peek();
        const char d = peek(1);
        const std::string pair{c, d};
        if (pair == "<>" || pair == "!=" || pair == "<=" || pair == ">=" || pair == "||") {
            advance();
            advance();
            token.text = pair;
            return;
        }
        static constexpr std::string_view singles = "=<>*,();.+-/%";
        if (singles.find(c) == std::string_view::npos) {
            fail(line_, column_, "unexpected character '" + std::string(1, c) + "'");
        }
        token.text = std::string(1, advance());
    }

    std::string_view text_;
    std::size_t position_ = 0;
    std::size_t line_ = 1;
    std::size_t column_ = 1;
};

}

std::vector<Token> tokenize(std::string_view text) {
    return Lexer{text}.run();
}

std::string located(const Token& token, std::string_view message) {
    return "line " + std::to_string(token.line) + ", column " + std::to_string(token.column) + ": " +
           std::string{message};
}

}
