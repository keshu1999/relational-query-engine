#ifndef RQE_TESTS_COMMON_STREAM_HELPERS_HPP
#define RQE_TESTS_COMMON_STREAM_HELPERS_HPP

#include <algorithm>
#include <ios>
#include <streambuf>
#include <string>

namespace rqe::test {

// A buffer that takes the first bytes it allows and fails every write after them, as a disk that fills does.
struct FillingBuffer : std::streambuf {
    explicit FillingBuffer(std::streamsize allowed) : allowed(allowed) {}

    int_type overflow(int_type c) override {
        if (traits_type::eq_int_type(c, traits_type::eof())) {
            return traits_type::not_eof(c);
        }
        if (allowed == 0) {
            return traits_type::eof();
        }
        allowed--;
        return c;
    }

    std::streamsize xsputn(const char*, std::streamsize size) override {
        const std::streamsize taken = std::min(size, allowed);
        allowed -= taken;
        return taken;
    }

    std::streamsize allowed;
};

// Input that marks when it has been read to its end, and output that refuses every write from then on.
// Together they fail only what the shell writes after its input ends.
struct EndingInput : std::streambuf {
    EndingInput(std::string text, bool& ended) : text(std::move(text)), ended(ended) {
        setg(this->text.data(), this->text.data(), this->text.data() + this->text.size());
    }

    int_type underflow() override {
        ended = true;
        return traits_type::eof();
    }

    std::string text;
    bool& ended;
};

struct RefusingAfterEnd : std::streambuf {
    explicit RefusingAfterEnd(const bool& ended) : ended(ended) {}

    int_type overflow(int_type c) override {
        return ended ? traits_type::eof() : traits_type::not_eof(c);
    }

    std::streamsize xsputn(const char*, std::streamsize size) override {
        return ended ? 0 : size;
    }

    const bool& ended;
};

}

#endif
