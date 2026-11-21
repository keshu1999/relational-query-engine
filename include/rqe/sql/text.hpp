#ifndef RQE_SQL_TEXT_HPP
#define RQE_SQL_TEXT_HPP

#include <cctype>
#include <string>
#include <string_view>

namespace rqe::sql {

// ASCII lower case, for names that match without regard to case.
[[nodiscard]] inline std::string lower_case(std::string_view text) {
    std::string result{text};
    for (char& c : result) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return result;
}

}

#endif
