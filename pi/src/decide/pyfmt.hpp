// Python 과 결과가 같은 수치 계산·문자열 표기 도구입니다(판단 계층 내부 전용).
// 판단 결과(가장 가까운 대상, 조준 좌표, 로그 문구)가 Python 판과 비트·글자 단위로 같아야 골든 비교와 기존 로그 분석이 맞아서 둡니다.
// 원본: CPython 3.14 의 math.hypot/math.dist(vector_norm), sum(Neumaier 보정 합), round(x, n), float.__repr__.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "messages/common.hpp"

namespace pi::decide {

// py_hypot 는 CPython math.hypot(x, y)·math.dist 와 같은 값을 돌려줍니다.
// libm hypot 은 마지막 비트가 다를 수 있어, 거리 동점·경계 비교가 Python 과 갈리지 않도록 CPython vector_norm 을 그대로 옮겼다.
double py_hypot(double x, double y);

// py_dist 는 두 점 사이 거리입니다(CPython math.dist).
// 거리 계산을 한 곳으로 모아 모든 비교가 같은 반올림을 쓰게 합니다.
double py_dist(const msg::PointF& a, const msg::PointF& b);

// py_sum 은 CPython sum() 의 실수 합(Neumaier 보정)입니다.
// 평균점(mean_point)·최소제곱 계수가 Python 과 마지막 비트까지 같도록 보정 합을 흉내 낸다.
double py_sum(const std::vector<double>& values);

// py_median 은 statistics.median 입니다(짝수 개면 가운데 둘의 평균).
// 보정 배율·이동 속도의 대표값을 Python 과 같게 고르려고 둡니다. values 는 비어 있지 않아야 한다.
double py_median(std::vector<double> values);

// py_round 는 Python round(x, ndigits) 입니다(10진 표기 기준 짝수 반올림).
// 진단 기록(trace)의 ms·초 값이 Python 판 기록과 같은 자릿수로 남게 합니다.
double py_round(double x, int ndigits);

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
nlohmann::json point_json(const msg::PointF& point);

// points_json 은 점 목록을 [[x, y], ...] 로 바꿉니다.
// 부대 점 목록을 진단 기록에 남길 때 쓴다.
nlohmann::json points_json(const std::vector<msg::PointF>& points);

// point_repr 는 점을 Python 튜플 str() 처럼 씁니다("(1.5, 2.0)").
// 표시 문구에 좌표 튜플을 넣을 때 Python 과 같은 글자를 만든다.
std::string point_repr(const msg::PointF& point);

}  // namespace pi::decide
