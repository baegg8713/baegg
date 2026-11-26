#include "ui/text.hpp"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <limits>

namespace pi::ui {

namespace {

// is_space 는 Python str.strip 이 떼는 ASCII 공백인지 판정합니다.
// isspace 는 로캘에 따라 결과가 바뀔 수 있어 고정 목록으로 판정한다.
bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

}  // namespace

std::string python_strip(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && is_space(text[begin])) begin++;
    while (end > begin && is_space(text[end - 1])) end--;
    return text.substr(begin, end - begin);
}

std::string python_repr_str(const std::string& text) {
    bool has_single = text.find('\'') != std::string::npos;
    bool has_double = text.find('"') != std::string::npos;
    char quote = (has_single && !has_double) ? '"' : '\'';
    std::string out(1, quote);
    for (char c : text) {
        if (c == '\\') out += "\\\\";
        else if (c == quote) { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    out += quote;
    return out;
}

std::int64_t python_int(const std::string& text) {
    auto fail = [&]() { return InputError("invalid literal for int() with base 10: " + python_repr_str(text)); };
    std::string body = python_strip(text);
    std::size_t i = 0;
    bool negative = false;
    if (i < body.size() && (body[i] == '+' || body[i] == '-')) {
        negative = body[i] == '-';
        i++;
    }
    if (i >= body.size()) throw fail();
    // 숫자 사이의 '_' 하나만 허용한다(Python: 1_000 은 되고 _1·1__0·1_ 은 안 된다).
    std::uint64_t value = 0;
    bool previous_digit = false;
    const std::uint64_t limit = negative ? static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1
                                         : static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    for (; i < body.size(); i++) {
        char c = body[i];
        if (c == '_') {
            if (!previous_digit || i + 1 >= body.size() || !std::isdigit(static_cast<unsigned char>(body[i + 1])))
                throw fail();
            previous_digit = false;
            continue;
        }
        if (!std::isdigit(static_cast<unsigned char>(c))) throw fail();
        std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
        if (value > (limit - digit) / 10) throw fail();
        value = value * 10 + digit;
        previous_digit = true;
    }
    if (negative) return value == limit ? std::numeric_limits<std::int64_t>::min() : -static_cast<std::int64_t>(value);
    return static_cast<std::int64_t>(value);
}

double python_float(const std::string& text) {
    std::string body = python_strip(text);
    auto fail = [&]() { return InputError("could not convert string to float: " + python_repr_str(text)); };
    if (body.empty()) throw fail();
    // strtod 는 16진수("0x1p3")도 받지만 Python float 는 받지 않으므로 먼저 거른다.
    if (body.find('x') != std::string::npos || body.find('X') != std::string::npos) throw fail();
    errno = 0;
    char* end = nullptr;
    double value = std::strtod(body.c_str(), &end);
    if (end != body.c_str() + body.size()) throw fail();
    return value;
}

std::string format_plus_g(double value) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%+g", value);
    return buffer;
}

std::string local_clock_text() {
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char buffer[16];
    std::strftime(buffer, sizeof(buffer), "%H:%M:%S", &local);
    return buffer;
}

}  // namespace pi::ui
