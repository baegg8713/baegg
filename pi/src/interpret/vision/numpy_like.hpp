/*
 * [파일 개요] src/interpret/vision/numpy_like.hpp
 * (앱으로서 설명) 이 파일은 화면 판독(interpret/vision) 코드 안에서만 쓰는 작은 수학 도구 모음입니다.
 *   옛 Python 판(legacy/pi_app/battle_vision.py 등)은 numpy 로 이미지를 잘라 쓰고 중앙값을 구했습니다.
 *   C++ 판이 골든 데이터(tests/data/vision)와 같은 결과를 내려면 numpy 의 미묘한 규칙(범위를 넘는 슬라이스는 조용히 잘림,
 *   짝수 개 중앙값은 가운데 두 값의 평균)을 똑같이 흉내 내야 해서 한 곳에 모았습니다.
 * (개발지식을 위한 설명) "포팅(porting)" 할 때는 알고리즘뿐 아니라 언어·라이브러리의 경계 동작까지 옮겨야 결과가 같아집니다.
 *   여기처럼 원본 라이브러리의 의미를 작은 함수로 감싸 두면, 판독 코드 본문은 Python 과 한 줄씩 대조하기 쉬워집니다.
 * (언어/문법 설명) 헤더에 inline 함수와 template 만 있는 "헤더 전용(header-only)" 파일입니다. .cpp 가 없어도 링크 오류가 나지 않습니다.
 */
// numpy 의 슬라이스·중앙값 의미를 옮긴 작은 도구입니다(판독 내부 전용).
// Python 판독 코드가 numpy 슬라이스의 자동 잘림과 짝수 개 중앙값(가운데 두 값 평균)에 기대므로, 같은 결과를 내려고 한 곳에 둔다.
#pragma once  // (언어/문법 설명) 같은 번역 단위에서 이 헤더가 두 번 include 되어도 한 번만 처리하게 하는 지시문(include guard 대용)

#include <algorithm>  // (언어/문법 설명) std::clamp, std::max, std::nth_element, std::max_element
#include <vector>

namespace pi::interpret::vision {  // (언어/문법 설명) C++17 중첩 namespace 문법. namespace pi { namespace interpret { namespace vision { 와 같다

/*
 * (앱으로서 설명) Span 은 이미지의 한 축(가로 또는 세로)에서 잘라 쓸 픽셀 범위입니다. 예: ROI 의 x 160~379.
 * (개발지식을 위한 설명) 반열린 구간 [begin, end) 는 길이 계산(end-begin)이 간단하고 빈 구간을 begin==end 로 표현할 수 있어
 *   C++ 반복자·Python 슬라이스·OpenCV cv::Range 가 모두 쓰는 관례입니다.
 * (언어/문법 설명) struct 멤버에 "= 0" 처럼 기본값을 주는 것은 C++11 의 기본 멤버 초기화(default member initializer)입니다.
 */
// Span 은 반열린 구간 [begin, end) 입니다(numpy 슬라이스 a:b 를 크기 n 축에 적용한 결과).
// 빈 구간은 begin == end 다.
struct Span {
    int begin = 0;
    int end = 0;
    int size() const { return end - begin; }  // (언어/문법 설명) const 멤버 함수: 객체를 바꾸지 않는다고 약속해 const Span 에서도 부를 수 있다
};

/*
 * (앱으로서 설명) slice 는 판독 코드가 "ROI 의 일부(예: 사각형 테두리 주변 5px)" 를 잘라 볼 때 이미지 밖으로 넘어가지 않게 범위를 맞춥니다.
 * (개발지식을 위한 설명) numpy 에서 a[100:300] 을 크기 219 축에 쓰면 오류 없이 a[100:219] 가 됩니다. OpenCV 는 범위를 넘으면 예외를 던지므로
 *   미리 잘라 주는 함수가 필요합니다.
 * (언어/문법 설명) inline 함수: 헤더에 정의해 여러 .cpp 가 include 해도 ODR(하나의 정의 규칙) 위반이 되지 않게 합니다.
 *   반환문 {a, b} 는 중괄호 초기화로 Span 을 만드는 집합 초기화(aggregate initialization)입니다.
 */
// slice 는 음수가 아닌 start·stop 을 크기 n 축에 numpy 처럼 적용합니다(끝을 넘으면 잘리고, 거꾸로면 빈 구간).
// 판독 코드의 인덱스는 모두 음수가 아니게 계산되므로 음수(끝에서 세기) 의미는 옮기지 않는다.
inline Span slice(int start, int stop, int n) {
    const int a = std::clamp(start, 0, n);  // (언어/문법 설명) std::clamp(v, lo, hi): v 를 [lo, hi] 안으로 자른다(C++17)
    const int b = std::clamp(stop, 0, n);
    return {a, std::max(a, b)};  // (개발지식을 위한 설명) stop < start 이면 빈 구간(begin==end)이 되도록 end 를 a 이상으로 맞춘다
}

/*
 * (앱으로서 설명) median 은 퇴각 창 판독(선 대비의 열별 중앙값) 같은 곳에서 JPEG 잡음에 흔들리지 않는 대표값을 얻는 데 쓰입니다.
 * (개발지식을 위한 설명) 중앙값은 평균보다 이상치(튀는 픽셀)에 강합니다. 전체 정렬(O(n log n)) 대신 nth_element(평균 O(n))로
 *   mid 번째 원소만 제자리에 놓고, 짝수 개일 때는 그 앞부분의 최댓값이 "가운데 아래 값" 이라는 성질을 이용합니다.
 * (언어/문법 설명) template <class T> 는 정수·실수 등 어떤 원소 타입의 vector 에도 쓰이게 하는 함수 템플릿입니다.
 *   인자를 값(std::vector<T> values)으로 받는 것은 의도적입니다. nth_element 가 순서를 바꾸므로 호출자의 원본을 지키려고 복사본을 씁니다.
 */
// median 은 정수 목록의 중앙값입니다(짝수 개면 가운데 두 값의 평균, np.median 과 같다).
// 비어 있으면 0 을 돌려준다(호출자가 비어 있지 않음을 보장한다).
template <class T>
double median(std::vector<T> values) {
    if (values.empty()) return 0;
    const std::size_t mid = values.size() / 2;  // (언어/문법 설명) std::size_t: 크기·인덱스용 부호 없는 정수 타입
    std::nth_element(values.begin(), values.begin() + mid, values.end());  // (언어/문법 설명) mid 위치에 "정렬했다면 올 값" 을 놓고, 앞은 그보다 작거나 같게, 뒤는 크거나 같게 나눈다
    const double upper = static_cast<double>(values[mid]);  // (언어/문법 설명) static_cast: 컴파일 시점에 검사되는 명시적 형 변환
    if (values.size() % 2) return upper;  // (개발지식을 위한 설명) 홀수 개면 가운데 값 하나가 곧 중앙값
    const double lower = static_cast<double>(*std::max_element(values.begin(), values.begin() + mid));  // (언어/문법 설명) max_element 는 반복자를 돌려주므로 * 로 값을 꺼낸다
    return (lower + upper) / 2;
}

}  // namespace pi::interpret::vision
