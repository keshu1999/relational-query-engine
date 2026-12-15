#ifndef RQE_SQL_TEXT_HPP
#define RQE_SQL_TEXT_HPP

#include <cctype>
#include <cstddef>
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

// Whether two names match without regard to ASCII case, as their lower_case forms would, without building those copies.
[[nodiscard]] inline bool same_name(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.size(); i++) {
        if (std::tolower(static_cast<unsigned char>(left[i])) != std::tolower(static_cast<unsigned char>(right[i]))) {
            return false;
        }
    }
    return true;
}

}

#endif
