// numpy 의 슬라이스·중앙값 의미를 옮긴 작은 도구입니다(판독 내부 전용).
// Python 판독 코드가 numpy 슬라이스의 자동 잘림과 짝수 개 중앙값(가운데 두 값 평균)에 기대므로, 같은 결과를 내려고 한 곳에 둔다.
#pragma once

#include <algorithm>
#include <vector>

namespace pi::interpret::vision {

// Span 은 반열린 구간 [begin, end) 입니다(numpy 슬라이스 a:b 를 크기 n 축에 적용한 결과).
// 빈 구간은 begin == end 다.
struct Span {
    int begin = 0;
    int end = 0;
    int size() const { return end - begin; }
};

// slice 는 음수가 아닌 start·stop 을 크기 n 축에 numpy 처럼 적용합니다(끝을 넘으면 잘리고, 거꾸로면 빈 구간).
// 판독 코드의 인덱스는 모두 음수가 아니게 계산되므로 음수(끝에서 세기) 의미는 옮기지 않는다.
inline Span slice(int start, int stop, int n) {
    const int a = std::clamp(start, 0, n);
    const int b = std::clamp(stop, 0, n);
    return {a, std::max(a, b)};
}

// median 은 정수 목록의 중앙값입니다(짝수 개면 가운데 두 값의 평균, np.median 과 같다).
// 비어 있으면 0 을 돌려준다(호출자가 비어 있지 않음을 보장한다).
template <class T>
double median(std::vector<T> values) {
    if (values.empty()) return 0;
    const std::size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + mid, values.end());
    const double upper = static_cast<double>(values[mid]);
    if (values.size() % 2) return upper;
    const double lower = static_cast<double>(*std::max_element(values.begin(), values.begin() + mid));
    return (lower + upper) / 2;
}

}  // namespace pi::interpret::vision
