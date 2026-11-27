/*
 * [파일 개요: decide/pyfmt.cpp]
 * (앱으로서 설명) pyfmt.hpp 함수들의 구현입니다. 대부분 CPython 소스(mathmodule.c, floatobject.c)의 알고리즘을 옮겼습니다.
 * (개발지식을 위한 설명) "오차 없는 변환(error-free transformation)" 기법이 핵심입니다. a+b 나 x*y 의 정확한 결과를
 *   double 두 개(hi: 반올림된 결과, lo: 잃어버린 오차)로 표현해 정밀도를 두 배 가까이 유지합니다.
 * (언어/문법 설명) 아래 익명 namespace 안의 함수는 이 .cpp 에서만 보이는 내부 함수입니다.
 */
// Python 과 같은 수치 계산·표기 구현입니다(pyfmt.hpp 설명 참고).
#include "decide/pyfmt.hpp"

#include <algorithm>
#include <cfloat>  // (언어/문법 설명) <cfloat>: DBL_MIN(가장 작은 정규 double) 같은 부동소수점 한계 매크로.
#include <charconv>  // (언어/문법 설명) <charconv>: std::to_chars - 로캘 영향 없이 숫자를 가장 짧은 왕복 가능한 문자열로 바꾸는 C++17 함수.
#include <cmath>  // (언어/문법 설명) <cmath>: fma, frexp, ldexp, sqrt, nearbyint 등 수학 함수.
#include <cstdio>  // (언어/문법 설명) <cstdio>: snprintf(크기 제한 있는 printf 서식 출력).
#include <cstdlib>
#include <limits>  // (언어/문법 설명) <limits>: std::numeric_limits<double>::quiet_NaN() 같은 타입별 한계값.

namespace pi::decide {

namespace {  // (언어/문법 설명) 익명(이름 없는) namespace: 안의 이름은 내부 연결(internal linkage)이 되어 다른 .cpp 와 이름이 충돌하지 않는다. C 의 static 함수와 같은 역할.

// DoubleLength 는 오차 없이 표현한 두 double 의 합(hi + lo)입니다.
// CPython vector_norm 이 제곱·덧셈의 반올림 오차를 따로 모으는 방식을 그대로 옮기려고 둡니다.
struct DoubleLength {
    double hi;
    double lo;
};

/*
 * (개발지식을 위한 설명) Fast2Sum(Dekker): |a| >= |b| 이면 x = fl(a+b) 이고 y = b - (x - a) 가 정확히 잃어버린 오차입니다.
 *   즉 a + b == x + y 가 수학적으로 정확히 성립합니다.
 */
// dl_fast_sum 은 |a| >= |b| 일 때 a + b 를 오차 없이 hi·lo 로 나눕니다(CPython dl_fast_sum).
// vector_norm 의 누적 합이 정확해야 Python 과 같은 결과가 나와서 둡니다.
DoubleLength dl_fast_sum(double a, double b) {
    const double x = a + b;
    const double z = x - a;
    const double y = b - z;
    return {x, y};  // (언어/문법 설명) {x, y} 로 반환 타입(DoubleLength)을 바로 만든다(반환문에서의 중괄호 초기화).
}

/*
 * (개발지식을 위한 설명) FMA(fused multiply-add)는 x*y+c 를 한 번만 반올림합니다. fma(x, y, -z) 는 z = fl(x*y) 일 때
 *   x*y 의 정확한 값과 z 의 차이(곱셈 반올림 오차)를 정확히 돌려줍니다.
 */
// dl_mul 은 x·y 를 fma 로 오차 없이 hi·lo 로 나눕니다(CPython dl_mul, fma 판).
// 제곱의 반올림 오차를 잃지 않아야 hypot 이 Python 과 같아져서 둡니다.
DoubleLength dl_mul(double x, double y) {
    const double z = x * y;
    const double zz = std::fma(x, y, -z);
    return {z, zz};
}

/*
 * (개발지식을 위한 설명) 흐름: (1) inf/nan/0 특수값 처리 → (2) frexp 로 최댓값의 2진 지수를 구해 2^-max_e 로 크기를 맞춤
 *   (오버플로·언더플로 방지) → (3) 각 성분 제곱을 hi/lo 로 나눠 합하고 오차는 frac1·frac2 에 모음
 *   → (4) sqrt 로 근사 h 를 구한 뒤 뉴턴 보정 한 번(h += x / 2h)으로 정확도를 올림 → (5) 크기를 되돌림.
 * (언어/문법 설명) double* vec: 배열의 첫 원소를 가리키는 포인터로 배열을 넘기는 C 스타일. 재귀 호출(아주 작은 수)도 있다.
 */
// vector_norm 은 CPython mathmodule.c 의 vector_norm 을 옮긴 것입니다(n=2 용).
// math.hypot·math.dist 가 libm 이 아니라 이 함수를 쓰므로, 같은 비트를 내려면 같은 알고리즘이어야 한다.
double vector_norm(double* vec, int n, double max, bool found_nan) {
    if (std::isinf(max)) return max;
    if (found_nan) return std::numeric_limits<double>::quiet_NaN();
    if (max == 0.0 || n <= 1) return max;
    int max_e = 0;
    std::frexp(max, &max_e);  // (언어/문법 설명) std::frexp(v, &e): v = m × 2^e (0.5<=m<1)로 나눠 지수 e 를 포인터 인자로 돌려준다. &max_e 는 변수 주소.
    if (max_e < -1023) {
        for (int i = 0; i < n; ++i) vec[i] /= DBL_MIN;
        return DBL_MIN * vector_norm(vec, n, max / DBL_MIN, found_nan);
    }
    const double scale = std::ldexp(1.0, -max_e);  // (언어/문법 설명) std::ldexp(1.0, k) = 1.0 × 2^k. 2의 거듭제곱 곱은 오차가 없다.
    double csum = 1.0, frac1 = 0.0, frac2 = 0.0;
    for (int i = 0; i < n; ++i) {
        double x = vec[i] * scale;
        const DoubleLength pr = dl_mul(x, x);
        const DoubleLength sm = dl_fast_sum(csum, pr.hi);
        csum = sm.hi;
        frac1 += pr.lo;
        frac2 += sm.lo;
    }
    double h = std::sqrt(csum - 1.0 + (frac1 + frac2));
    const DoubleLength pr = dl_mul(-h, h);
    const DoubleLength sm = dl_fast_sum(csum, pr.hi);
    csum = sm.hi;
    frac1 += pr.lo;
    frac2 += sm.lo;
    const double x = csum - 1.0 + (frac1 + frac2);
    h += x / (2.0 * h);
    return h / scale;
}

// (언어/문법 설명) 익명 namespace 끝. 아래부터는 헤더에 선언된 공개 함수들.
}  // namespace

double py_hypot(double x, double y) {
    double vec[2] = {std::fabs(x), std::fabs(y)};  // (언어/문법 설명) std::fabs: double 절댓값. 배열 vec 를 중괄호로 초기화.
    bool found_nan = std::isnan(vec[0]) || std::isnan(vec[1]);
    double max = 0.0;
    for (double v : vec)  // (언어/문법 설명) 범위 기반 for 로 고정 배열도 순회할 수 있다. 중괄호 없이 한 문장만 반복 본문이 된다.
        if (!std::isnan(v) && v > max) max = v;
    return vector_norm(vec, 2, max, found_nan);
}

double py_dist(const msg::PointF& a, const msg::PointF& b) { return py_hypot(a.x - b.x, a.y - b.y); }

double py_sum(const std::vector<double>& values) {
    // CPython 3.12+ 의 sum() 은 실수를 Neumaier 보정으로 더한다(끝에 보정값을 한 번 더한다).
    double result = 0.0;
    double c = 0.0;
    for (double x : values) {
        const double t = result + x;
        if (std::fabs(result) >= std::fabs(x))  // (개발지식을 위한 설명) Neumaier: 둘 중 큰 쪽 기준으로 잃은 오차를 c 에 모은다(Kahan 보다 큰 값이 뒤에 와도 안전).
            c += (result - t) + x;
        else
            c += (x - t) + result;
        result = t;
    }
    if (c != 0.0 && std::isfinite(c)) result += c;
    return result;
}

double py_median(std::vector<double> values) {
    std::sort(values.begin(), values.end());  // (언어/문법 설명) std::sort(begin, end): 반복자 구간을 오름차순 정렬(평균 O(n log n)).
    const std::size_t n = values.size();
    if (n % 2 == 1) return values[n / 2];  // (언어/문법 설명) % 는 나머지. 홀수 개면 가운데 하나, 짝수 개면 가운데 둘의 평균.
    return (values[n / 2 - 1] + values[n / 2]) / 2;
}

double py_round(double x, int ndigits) {
    if (!std::isfinite(x)) return x;
    // glibc printf 는 정확한 2진 값을 짝수 반올림으로 10진 변환한다. CPython round 의 dtoa(mode 3)와 같은 결과다.
    // (언어/문법 설명) 고정 크기 char 배열 버퍼. sizeof buffer 는 배열 크기(512)이고, "%.*f" 의 * 는 자릿수를 인자(ndigits)로 받는다는 뜻.
    char buffer[512];
    std::snprintf(buffer, sizeof buffer, "%.*f", ndigits, x);
    return std::strtod(buffer, nullptr);  // (언어/문법 설명) std::strtod: 문자열을 double 로 다시 읽는다. nullptr 은 "끝 위치는 필요 없음".
}

int py_round_int(double x) { return static_cast<int>(std::nearbyint(x)); }  // (언어/문법 설명) static_cast<int>: double → int 명시적 변환. nearbyint 가 이미 정수 값이라 잘림 없이 변환된다.

std::string py_repr(double x) {
    if (std::isnan(x)) return "nan";
    if (std::isinf(x)) return x > 0 ? "inf" : "-inf";
    char buffer[64];
    // (언어/문법 설명) 구조적 바인딩(C++17): to_chars 가 돌려주는 구조체의 두 멤버(끝 포인터, 오류 코드)를 auto [end, ec] 로 나눠 받는다.
    auto [end, ec] = std::to_chars(buffer, buffer + sizeof buffer, x, std::chars_format::scientific);
    std::string text(buffer, end);  // (언어/문법 설명) std::string(시작 포인터, 끝 포인터) 생성자: 그 구간의 글자로 문자열을 만든다.
    // text = [-]d[.ddd]e±XX → 부호, 숫자열, 10진 지수로 나눈다.
    bool negative = false;
    std::size_t pos = 0;
    if (text[0] == '-') {
        negative = true;
        pos = 1;
    }
    // (개발지식을 위한 설명) 과학 표기를 (부호, 유효숫자열, 지수)로 쪼갠 뒤 Python repr 규칙(지수 -4 이하·16 초과면 과학 표기, 정수면 ".0")으로 다시 조립한다.
    const std::size_t e_pos = text.find('e');  // (언어/문법 설명) std::string::find: 찾은 위치 인덱스(없으면 std::string::npos). substr(pos, len) 은 부분 문자열.
    std::string mantissa = text.substr(pos, e_pos - pos);
    const int exponent = std::stoi(text.substr(e_pos + 1));
    std::string digits;
    for (char ch : mantissa)
        if (ch != '.') digits += ch;
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();  // (언어/문법 설명) back()/pop_back(): 마지막 글자 보기/지우기. 뒤쪽 0 을 지워 최단 유효숫자만 남긴다.
    const int decpt = exponent + 1;
    std::string out = negative ? "-" : "";
    if (decpt <= -4 || decpt > 16) {
        out += digits[0];
        if (digits.size() > 1) out += "." + digits.substr(1);
        char exp_text[16];
        std::snprintf(exp_text, sizeof exp_text, "e%c%02d", exponent < 0 ? '-' : '+', std::abs(exponent));
        out += exp_text;
        return out;
    }
    if (decpt <= 0) {
        out += "0." + std::string(static_cast<std::size_t>(-decpt), '0') + digits;
        return out;
    }
    if (static_cast<std::size_t>(decpt) >= digits.size()) {
        out += digits + std::string(static_cast<std::size_t>(decpt) - digits.size(), '0') + ".0";
        return out;
    }
    out += digits.substr(0, static_cast<std::size_t>(decpt)) + "." + digits.substr(static_cast<std::size_t>(decpt));
    return out;
}

std::string py_fixed(double x, int precision) {
    char buffer[512];
    std::snprintf(buffer, sizeof buffer, "%.*f", precision, x);
    return buffer;  // (언어/문법 설명) char 배열을 std::string 반환 타입으로 return 하면 암시적으로 std::string 이 만들어진다.
}

std::string py_number(const nlohmann::json& value) {
    if (value.is_number_integer()) return value.dump();  // (언어/문법 설명) nlohmann::json 의 타입 검사(is_number_integer 등)와 dump()(JSON 문자열화), get<T>()(C++ 값으로 꺼내기).
    if (value.is_number_float()) return py_repr(value.get<double>());
    if (value.is_null()) return "None";
    if (value.is_boolean()) return value.get<bool>() ? "True" : "False";
    return value.dump();
}

std::string py_str_int(const std::optional<long long>& value) {
    return value ? std::to_string(*value) : std::string("None");
}

std::string hex4(long long value) {
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%04llX", value);  // (언어/문법 설명) %04llX: long long 을 대문자 16진수, 최소 4자리, 빈자리는 0 으로.
    return buffer;
}

nlohmann::json point_json(const msg::PointF& point) { return nlohmann::json::array({point.x, point.y}); }  // (언어/문법 설명) json::array({...}): 초기화 리스트로 JSON 배열 [x, y] 를 만든다.

nlohmann::json points_json(const std::vector<msg::PointF>& points) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& point : points) out.push_back(point_json(point));  // (언어/문법 설명) push_back: JSON 배열 끝에 원소 추가(vector 와 같은 사용법).
    return out;
}

std::string point_repr(const msg::PointF& point) {
    return "(" + py_repr(point.x) + ", " + py_repr(point.y) + ")";
}

}  // namespace pi::decide
