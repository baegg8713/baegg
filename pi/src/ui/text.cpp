/*
 * [파일 개요] ui/text.cpp
 * (앱으로서 설명) text.hpp 의 Python 호환 문자열 함수 구현. 결과 문구가 테스트 리터럴과 정확히 같아야 한다.
 * (개발지식을 위한 설명) 표준 라이브러리 변환 함수(std::stoll, std::stod)는 규칙이 Python 과 달라('_' 불가, 앞부분만 읽고 멈춤 등)
 *   직접 파서를 짰다. 오버플로 검사는 '곱하기 전에' 한계와 비교하는 방식으로 정수 오버플로(정의되지 않은 동작)를 피한다.
 */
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
// (언어/문법 설명) '\t'(탭) '\v'(수직 탭) '\f'(폼 피드) 같은 이스케이프 문자를 직접 나열해 로캘 의존을 없앤다.
bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

}  // namespace

// (언어/문법 설명) std::size_t: 크기·인덱스용 부호 없는 정수. substr(시작, 길이) 은 부분 문자열 복사.
std::string python_strip(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && is_space(text[begin])) begin++;
    while (end > begin && is_space(text[end - 1])) end--;
    return text.substr(begin, end - begin);
}

// (언어/문법 설명) std::string::npos 는 find 가 못 찾았을 때의 값. std::string out(1, quote) 는 quote 한 글자짜리 문자열.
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

/*
 * (개발지식을 위한 설명) 직접 만든 10진 정수 파서. 부호 → 숫자/'_' 반복. 음수 최솟값(-2^63)은 양수 최댓값보다 1 크므로
 *   한계(limit)를 부호에 따라 다르게 잡고, 마지막에 value==limit 이면 int64 최솟값을 돌려준다.
 *   'value > (limit - digit) / 10' 은 value*10+digit > limit 을 오버플로 없이 검사하는 식이다.
 * (언어/문법 설명) auto fail = [&]() { ... }; 는 바깥 변수(text)를 참조로 캡처하는 람다. 'throw fail();' 로 예외 객체를 만들어 던진다.
 *   std::isdigit 에 char 를 unsigned char 로 바꿔 넘기는 이유: 음수 char(한글 UTF-8 바이트)를 넘기면 정의되지 않은 동작이다.
 */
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

/*
 * (언어/문법 설명) std::strtod(시작, &end): 실수로 읽고 읽기를 멈춘 위치를 end 에 돌려준다. end 가 문자열 끝이 아니면 뒤에 쓰레기가 있다는 뜻.
 *   errno 는 C 라이브러리의 전역 오류 코드(여기서는 초기화만 하고 범위 초과는 Python 처럼 inf 로 받아들인다).
 */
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

std::string format_g(double value) {
    char buffer[64];
    std::snprintf(buffer, sizeof buffer, "%.10g", value);
    return buffer;
}

// (언어/문법 설명) snprintf 의 '%+g': 부호를 항상 붙이고 유효숫자 6자리 일반 형식. char 배열을 std::string 으로 반환할 때 자동 변환된다.
std::string format_plus_g(double value) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%+g", value);
    return buffer;
}

// (언어/문법 설명) localtime_r 은 스레드 안전한 POSIX 판 localtime(결과를 호출자가 준 tm 에 쓴다). std::tm local{} 의 {} 는 0 초기화.
std::string local_clock_text() {
    std::time_t now = std::time(nullptr);
    std::tm local{};
    localtime_r(&now, &local);
    char buffer[16];
    std::strftime(buffer, sizeof(buffer), "%H:%M:%S", &local);
    return buffer;
}

}  // namespace pi::ui
