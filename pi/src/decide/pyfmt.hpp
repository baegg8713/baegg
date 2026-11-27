/*
 * [파일 개요: decide/pyfmt.hpp]
 * (앱으로서 설명) 이 앱은 원래 Python 으로 만들어졌다가 C++ 로 옮겨졌습니다. 옮길 때 "동작을 한 비트도 바꾸지 않는다"가
 *   원칙이었고, 그 검증 수단이 Python 판을 돌려 만든 골든 데이터(tests/data/decide)입니다. 이 파일의 함수들은
 *   Python 의 수치 연산(math.hypot, sum, round, statistics.median)과 문자열 표기(repr, f-string, str)를
 *   C++ 에서 똑같이 재현합니다. 판단 결과(누를 좌표, 고를 대상)와 로그 문구가 Python 판과 같아집니다.
 * (개발지식을 위한 설명) 부동소수점(IEEE 754 double)은 연산 순서·알고리즘에 따라 마지막 비트가 달라집니다.
 *   예) libm 의 hypot 과 CPython 의 hypot 은 다를 수 있고, 단순 누적 합과 보정 합(Neumaier)도 다릅니다.
 *   두 거리가 "같은지" 비교하는 코드에서는 이 1비트 차이가 다른 대상을 고르게 만듭니다.
 *   또 Python round 는 은행원 반올림(banker's rounding: .5 는 짝수 쪽, round(2.5)=2)이라 C 의 round(2.5)=3 과 다릅니다.
 * (언어/문법 설명) nlohmann::json 은 C++ 에서 JSON 을 다루는 헤더 전용 라이브러리입니다(json 객체를 map/vector 처럼 씀).
 */
// Python 과 결과가 같은 수치 계산·문자열 표기 도구입니다(판단 계층 내부 전용).
// 판단 결과(가장 가까운 대상, 조준 좌표, 로그 문구)가 Python 판과 비트·글자 단위로 같아야 골든 비교와 기존 로그 분석이 맞아서 둡니다.
// 원본: CPython 3.14 의 math.hypot/math.dist(vector_norm), sum(Neumaier 보정 합), round(x, n), float.__repr__.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>  // (언어/문법 설명) <...> 로 감싼 include 는 시스템/외부 라이브러리 헤더, "..." 는 프로젝트 헤더(관례).

#include "messages/common.hpp"

namespace pi::decide {

/*
 * (개발지식을 위한 설명) hypot(x, y) = sqrt(x² + y²) 이지만, 그대로 계산하면 큰 수에서 오버플로, 작은 수에서 언더플로가 나고
 *   반올림 오차가 쌓입니다. CPython 은 최댓값으로 크기를 맞춘(scale) 뒤 오차를 따로 모으는 정밀 알고리즘을 씁니다.
 */
// py_hypot 는 CPython math.hypot(x, y)·math.dist 와 같은 값을 돌려줍니다.
// libm hypot 은 마지막 비트가 다를 수 있어, 거리 동점·경계 비교가 Python 과 갈리지 않도록 CPython vector_norm 을 그대로 옮겼다.
double py_hypot(double x, double y);

// py_dist 는 두 점 사이 거리입니다(CPython math.dist).
// 거리 계산을 한 곳으로 모아 모든 비교가 같은 반올림을 쓰게 합니다.
double py_dist(const msg::PointF& a, const msg::PointF& b);

/*
 * (개발지식을 위한 설명) 보정 합(compensated summation): 실수를 더할 때 잃어버리는 작은 오차를 별도 변수에 모았다가
 *   마지막에 더합니다(Kahan 합의 개선판인 Neumaier 알고리즘). 많은 값을 더해도 오차가 거의 쌓이지 않습니다.
 */
// py_sum 은 CPython sum() 의 실수 합(Neumaier 보정)입니다.
// 평균점(mean_point)·최소제곱 계수가 Python 과 마지막 비트까지 같도록 보정 합을 흉내 낸다.
double py_sum(const std::vector<double>& values);

/*
 * (개발지식을 위한 설명) 중앙값(median)은 이상치(outlier)에 강한 대표값이라 좌표 보정 배율·카메라 이동 속도에 씁니다.
 * (언어/문법 설명) 인자를 값(std::vector<double> values)으로 받는 이유: 안에서 정렬해야 하므로 어차피 복사가 필요합니다.
 */
// py_median 은 statistics.median 입니다(짝수 개면 가운데 둘의 평균).
// 보정 배율·이동 속도의 대표값을 Python 과 같게 고르려고 둡니다. values 는 비어 있지 않아야 한다.
double py_median(std::vector<double> values);

// py_round 는 Python round(x, ndigits) 입니다(10진 표기 기준 짝수 반올림).
// 진단 기록(trace)의 ms·초 값이 Python 판 기록과 같은 자릿수로 남게 합니다.
double py_round(double x, int ndigits);

/*
 * (개발지식을 위한 설명) 은행원 반올림(round half to even): 2.5→2, 3.5→4. 많은 값을 반올림할 때 위쪽 치우침이 없습니다.
 *   std::nearbyint 는 현재 반올림 모드(기본: 짝수 반올림)를 따르므로 Python round(x) 와 같습니다.
 */
// py_round_int 는 Python round(x) 입니다(정수로, .5 는 짝수 쪽).
// 화면 좌표 반올림이 Python 과 같아야 같은 픽셀을 누르므로 nearbyint 를 쓴다.
int py_round_int(double x);

// py_repr 는 Python float repr(최단 왕복 표기, 정수 값이면 ".0")입니다.
// 로그 문구에 실수를 넣을 때 Python 과 같은 글자를 만들려고 둡니다.
std::string py_repr(double x);

// py_fixed 는 Python f"{x:.Nf}" 입니다.
// 로그의 거리·나이 표기(소수 1자리 등)를 Python 과 같게 만든다.
std::string py_fixed(double x, int precision);

// py_number 는 JSON 숫자를 Python str() 처럼 씁니다(정수는 정수, 실수는 repr).
// 설정 파일에서 읽은 값이 int 인지 float 인지에 따라 Python 표시가 달라서 JSON 의 타입을 따른다.
std::string py_number(const nlohmann::json& value);

// py_str_int 는 선택 정수를 Python str() 처럼 씁니다(없으면 "None").
// 본캐 ID·포만감처럼 아직 모르는 값을 Python 판과 같은 "None" 으로 보여 주려고 둡니다.
std::string py_str_int(const std::optional<long long>& value);

// hex4 는 정수를 대문자 4자리 16진수로 씁니다(Python f"{x:04X}").
// 객체 ID 표기를 Python 로그와 같게 맞춘다.
std::string hex4(long long value);

// point_json 은 점을 [x, y] JSON 배열로 바꿉니다(Python 튜플의 json.dumps 결과).
// 진단 기록에 좌표를 남길 때 Python 판 trace.jsonl 과 같은 모양을 쓰게 합니다.
nlohmann::json point_json(const msg::PointF& point);  // (언어/문법 설명) nlohmann::json 을 값으로 돌려준다. 함수 반환 시 복사 생략/이동(move)이 되어 비용이 작다.

// points_json 은 점 목록을 [[x, y], ...] 로 바꿉니다.
// 부대 점 목록을 진단 기록에 남길 때 쓴다.
nlohmann::json points_json(const std::vector<msg::PointF>& points);

// point_repr 는 점을 Python 튜플 str() 처럼 씁니다("(1.5, 2.0)").
// 표시 문구에 좌표 튜플을 넣을 때 Python 과 같은 글자를 만든다.
std::string point_repr(const msg::PointF& point);

}  // namespace pi::decide
