// Python 과 같은 수치 계산·표기 구현입니다(pyfmt.hpp 설명 참고).
#include "decide/pyfmt.hpp"

#include <algorithm>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace pi::decide {

namespace {

// DoubleLength 는 오차 없이 표현한 두 double 의 합(hi + lo)입니다.
// CPython vector_norm 이 제곱·덧셈의 반올림 오차를 따로 모으는 방식을 그대로 옮기려고 둡니다.
struct DoubleLength {
    double hi;
    double lo;
};

// dl_fast_sum 은 |a| >= |b| 일 때 a + b 를 오차 없이 hi·lo 로 나눕니다(CPython dl_fast_sum).
// vector_norm 의 누적 합이 정확해야 Python 과 같은 결과가 나와서 둡니다.
DoubleLength dl_fast_sum(double a, double b) {
    const double x = a + b;
    const double z = x - a;
    const double y = b - z;
    return {x, y};
}

// dl_mul 은 x·y 를 fma 로 오차 없이 hi·lo 로 나눕니다(CPython dl_mul, fma 판).
// 제곱의 반올림 오차를 잃지 않아야 hypot 이 Python 과 같아져서 둡니다.
DoubleLength dl_mul(double x, double y) {
    const double z = x * y;
    const double zz = std::fma(x, y, -z);
    return {z, zz};
}

// vector_norm 은 CPython mathmodule.c 의 vector_norm 을 옮긴 것입니다(n=2 용).
// math.hypot·math.dist 가 libm 이 아니라 이 함수를 쓰므로, 같은 비트를 내려면 같은 알고리즘이어야 한다.
double vector_norm(double* vec, int n, double max, bool found_nan) {
    if (std::isinf(max)) return max;
    if (found_nan) return std::numeric_limits<double>::quiet_NaN();
    if (max == 0.0 || n <= 1) return max;
    int max_e = 0;
    std::frexp(max, &max_e);
    if (max_e < -1023) {
        for (int i = 0; i < n; ++i) vec[i] /= DBL_MIN;
        return DBL_MIN * vector_norm(vec, n, max / DBL_MIN, found_nan);
    }
    const double scale = std::ldexp(1.0, -max_e);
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

}  // namespace

double py_hypot(double x, double y) {
    double vec[2] = {std::fabs(x), std::fabs(y)};
    bool found_nan = std::isnan(vec[0]) || std::isnan(vec[1]);
    double max = 0.0;
    for (double v : vec)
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
        if (std::fabs(result) >= std::fabs(x))
            c += (result - t) + x;
        else
            c += (x - t) + result;
        result = t;
    }
    if (c != 0.0 && std::isfinite(c)) result += c;
    return result;
}

double py_median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    if (n % 2 == 1) return values[n / 2];
    return (values[n / 2 - 1] + values[n / 2]) / 2;
}

double py_round(double x, int ndigits) {
    if (!std::isfinite(x)) return x;
    // glibc printf 는 정확한 2진 값을 짝수 반올림으로 10진 변환한다. CPython round 의 dtoa(mode 3)와 같은 결과다.
    char buffer[512];
    std::snprintf(buffer, sizeof buffer, "%.*f", ndigits, x);
    return std::strtod(buffer, nullptr);
}

int py_round_int(double x) { return static_cast<int>(std::nearbyint(x)); }

std::string py_repr(double x) {
    if (std::isnan(x)) return "nan";
    if (std::isinf(x)) return x > 0 ? "inf" : "-inf";
    char buffer[64];
    auto [end, ec] = std::to_chars(buffer, buffer + sizeof buffer, x, std::chars_format::scientific);
    std::string text(buffer, end);
    // text = [-]d[.ddd]e±XX → 부호, 숫자열, 10진 지수로 나눈다.
    bool negative = false;
    std::size_t pos = 0;
    if (text[0] == '-') {
        negative = true;
        pos = 1;
    }
    const std::size_t e_pos = text.find('e');
    std::string mantissa = text.substr(pos, e_pos - pos);
    const int exponent = std::stoi(text.substr(e_pos + 1));
    std::string digits;
    for (char ch : mantissa)
        if (ch != '.') digits += ch;
    while (digits.size() > 1 && digits.back() == '0') digits.pop_back();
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
    return buffer;
}

std::string py_number(const nlohmann::json& value) {
    if (value.is_number_integer()) return value.dump();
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
    std::snprintf(buffer, sizeof buffer, "%04llX", value);
    return buffer;
}

nlohmann::json point_json(const msg::PointF& point) { return nlohmann::json::array({point.x, point.y}); }

nlohmann::json points_json(const std::vector<msg::PointF>& points) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& point : points) out.push_back(point_json(point));
    return out;
}

std::string point_repr(const msg::PointF& point) {
    return "(" + py_repr(point.x) + ", " + py_repr(point.y) + ")";
}

}  // namespace pi::decide
