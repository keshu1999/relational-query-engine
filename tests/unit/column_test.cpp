#include "rqe/data/column.hpp"

#include <exception>
#include <iostream>
#include <stdexcept>

namespace {

void require(bool condition, const char* message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

}

int main()
{
    try {
        const rqe::Column id{"student_id", rqe::DataType::Int64};
        require(id.name == "student_id", "column name was not preserved");
        require(id.type == rqe::DataType::Int64, "column type was not preserved");
        require(!id.nullable, "columns must default to non-nullable");
        std::cout << "PASS: metadata and default nullability\n";

        const rqe::Column name{"name", rqe::DataType::String, true};
        require(name.name == "name", "nullable column name was not preserved");
        require(name.type == rqe::DataType::String, "nullable column type was not preserved");
        require(name.nullable, "explicit nullable flag was not preserved");

        const rqe::Column active{"active", rqe::DataType::Boolean, false};
        require(!active.nullable, "explicit non-nullable flag was not preserved");
        std::cout << "PASS: explicit nullability\n";

        std::string source{"score"};
        const rqe::Column score{source, rqe::DataType::Double};
        source[0] = 'X';
        require(score.name == "score", "column must own its name");
        std::cout << "PASS: name ownership\n";
        
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
