/*
 * [파일 개요: decide/geometry.cpp]
 * (앱으로서 설명) geometry.hpp 의 좌표·조준 계산 구현입니다. 수치 상수(프레임 크기, 배율, 연관 반경, 전투 화면 경계)는
 *   common/screen_geometry.hpp 한 곳에 있어 해석 계층(vision)과 판단 계층이 같은 값을 씁니다.
 * (개발지식을 위한 설명) Python 판과 결과를 맞추기 위해 합계·거리·반올림을 py_sum/py_dist/py_round_int 로 계산합니다.
 */
// 대상 선택·조준점·화면 좌표 변환 구현입니다(geometry.hpp 설명 참고).
#include "decide/geometry.hpp"

#include <algorithm>  // (언어/문법 설명) <algorithm>: std::min 등 범용 알고리즘 함수.

#include "common/screen_geometry.hpp"
#include "decide/pyfmt.hpp"

namespace pi::decide {

// (언어/문법 설명) using 선언: common::kXxx 를 이 파일 안에서 접두어 없이 kXxx 로 쓰게 한다(using namespace 보다 범위가 좁아 안전).
using common::kAssociationRadius;
using common::kDesktopFrameHeight;
using common::kDesktopFrameWidth;
using common::kFrameCenterX;
using common::kFrameCenterY;
using common::kFrameHeight;
using common::kFrameWidth;

// (언어/문법 설명) 집합체 중괄호 초기화: 멤버 선언 순서(left, top, right, bottom)대로 값을 채운다.
const PlayfieldBounds kPlayfield{common::kPlayfieldLeft, common::kPlayfieldTop, common::kPlayfieldRight,
                                 common::kPlayfieldBottom};

std::optional<std::size_t> nearest_index(const msg::PointF& origin, const std::vector<NearestCandidate>& candidates) {
    if (candidates.empty()) return std::nullopt;  // (언어/문법 설명) empty(): 원소가 없으면 true. 후보가 없으면 바로 빈 optional 을 돌려준다.
    std::size_t best = 0;  // (개발지식을 위한 설명) 0번 후보를 임시 최선으로 두고 나머지와 비교하는 전형적인 최솟값 탐색.
    double best_distance = py_dist(origin, {candidates[0].x, candidates[0].y});  // (언어/문법 설명) {a, b} 로 PointF 임시 객체를 바로 만들어 넘긴다(중괄호 초기화).
    for (std::size_t index = 1; index < candidates.size(); ++index) {  // (언어/문법 설명) ++index: 전위 증가. 반복자·정수 모두 관례적으로 전위를 쓴다.
        const double distance = py_dist(origin, {candidates[index].x, candidates[index].y});
        // 같은 값이면 앞 후보를 남긴다(Python min 의 첫 번째 최소).
        if (distance < best_distance || (distance == best_distance && candidates[index].rank < candidates[best].rank)) {
            best = index;
            best_distance = distance;
        }
    }
    return best;
}

msg::PointI lead_cursor(const msg::PointF& own, const msg::PointF& target, double lead, const msg::PointF& scales,
                        const PlayfieldBounds& bounds) {
    // (개발지식을 위한 설명) 축(x,y)을 배열로 두면 같은 계산을 for 문 하나로 두 축에 적용할 수 있다.
    const double vector[2] = {own.x - target.x, own.y - target.y};  // (언어/문법 설명) C 스타일 고정 배열 double[2]. 크기가 컴파일 시간에 정해지고 스택에 놓인다.
    const double scale[2] = {scales.x, scales.y};
    const double pixel[2] = {target.x, target.y};
    const double low[2] = {bounds.left, bounds.top};
    const double high[2] = {bounds.right, bounds.bottom};
    // 거리를 데스크톱 px 로 재야 lead(데스크톱 px)와 단위가 맞는다. 1 을 넘지 않게 해 내 부대 중심을 지나치지 않는다.
    const double distance = py_hypot(vector[0] * scale[0], vector[1] * scale[1]);
    double fraction = distance != 0 ? std::min(1.0, lead / distance) : 0.0;  // (언어/문법 설명) 삼항 연산자로 0 나누기를 피한다. std::min(1.0, ...) 은 두 값 중 작은 것.
    for (int axis = 0; axis < 2; ++axis) {
        if (vector[axis] != 0) {
            // 오른쪽·아래 경계는 제외 경계라 데스크톱 1px(1/scale 프레임 px) 안쪽을 한계로 둔다.
            // target 이 이미 경계 밖이면 비율이 음수가 되어 반대로 밀릴 수 있다(Python·C++ 원본과 같다).
            const double edge = vector[axis] > 0 ? high[axis] - 1 / scale[axis] : low[axis];
            fraction = std::min(fraction, (edge - pixel[axis]) / vector[axis]);
        }
    }
    return {py_round_int((pixel[0] + vector[0] * fraction) * scale[0]),  // (앱으로서 설명) HID 로 보낼 정수 데스크톱 좌표로 바꾼다. Python round 와 같은 짝수 반올림.
            py_round_int((pixel[1] + vector[1] * fraction) * scale[1])};
}

msg::PointF project_target(const msg::PointF& camera, const msg::PointF& point, const msg::PointF& scale) {
    // (개발지식을 위한 설명) 프레임 중심 + (미니맵 차이 × 배율): 미니맵 1px 이 화면 몇 px 인지가 scale.
    return {kFrameCenterX + (point.x - camera.x) * scale.x, kFrameCenterY + (point.y - camera.y) * scale.y};
}

msg::PointF toward(const msg::PointF& from, const msg::PointF& to, double distance) {
    const double length = py_dist(from, to);
    if (distance <= 0 || length == 0) return from;
    const double fraction = std::min(1.0, distance / length);
    return {from.x + (to.x - from.x) * fraction, from.y + (to.y - from.y) * fraction};
}

msg::PointI desktop_cursor(const msg::PointF& point) {
    return {py_round_int(point.x * kDesktopFrameWidth / kFrameWidth),
            py_round_int(point.y * kDesktopFrameHeight / kFrameHeight)};
}

msg::PointI attack_cursor(const msg::PointF& own, const msg::PointF& target, double lead_px) {
    const msg::PointF scales{static_cast<double>(kDesktopFrameWidth) / kFrameWidth,  // (언어/문법 설명) static_cast<double>: 정수 나눗셈(1920/1280 = 1)을 피하려고 실수로 명시 변환한다.
                             static_cast<double>(kDesktopFrameHeight) / kFrameHeight};
    return lead_cursor(own, target, lead_px, scales, kPlayfield);
}

bool in_playfield(const msg::PointF& point) {
    return kPlayfield.left <= point.x && point.x < kPlayfield.right && kPlayfield.top <= point.y &&  // (개발지식을 위한 설명) 반열린 구간 [left, right): 오른쪽·아래 경계는 포함하지 않는다.
           point.y < kPlayfield.bottom;
}

msg::PointF mean_point(const std::vector<msg::PointF>& points) {
    std::vector<double> xs, ys;  // (언어/문법 설명) 한 줄에 두 vector 선언. 범위 기반 for(for (auto& x : v))로 각 점을 순회한다.
    for (const auto& point : points) {
        xs.push_back(point.x);
        ys.push_back(point.y);
    }
    const double count = static_cast<double>(points.size());
    return {py_sum(xs) / count, py_sum(ys) / count};
}

std::optional<ScreenGroup> visible_enemy_group(const std::optional<msg::BattleScene>& scene, const msg::PointF& camera,
                                               const std::vector<msg::PointF>& group_points,
                                               const std::vector<msg::PointF>& excluded, const msg::PointF& scale) {
    if (!scene || scene->center_overlay || group_points.empty()) return std::nullopt;  // (언어/문법 설명) scene 은 optional 이라 -> 로 안의 값 멤버에 접근한다. 하나라도 조건이 맞으면 빈 결과(early return).
    std::vector<msg::HealthBar> bars;
    std::vector<msg::PointF> points;
    std::vector<double> errors;
    for (const auto& bar : scene->bars) {  // (언어/문법 설명) const auto& : 원소 타입을 컴파일러가 추론하고, 복사 없이 읽기 전용 참조로 순회한다.
        if (!in_playfield(bar.anchor)) continue;  // (언어/문법 설명) continue: 이 반복의 나머지를 건너뛰고 다음 체력바로.
        // project_target 의 역변환: 화면 발밑점을 미니맵 좌표로 옮긴다.
        const msg::PointF point{camera.x + (bar.anchor.x - kFrameCenterX) / scale.x,
                                camera.y + (bar.anchor.y - kFrameCenterY) / scale.y};
        double error = py_dist(point, group_points[0]);  // (개발지식을 위한 설명) 대상 부대의 여러 점 중 가장 가까운 점까지의 거리(최소 거리)를 오차로 쓴다.
        for (std::size_t i = 1; i < group_points.size(); ++i) error = std::min(error, py_dist(point, group_points[i]));
        bool clear = error <= kAssociationRadius;
        for (const auto& dot : excluded)
            if (!(py_dist(point, dot) > error + 1.2)) clear = false;  // (앱으로서 설명) 다른 부대 점이 대상 오차 + 1.2px 이내로 가까우면 애매하다고 보고 제외한다.
        if (clear) {
            bars.push_back(bar);
            points.push_back(point);
            errors.push_back(error);
        }
    }
    if (bars.empty()) return std::nullopt;
    std::vector<msg::PointF> anchors;
    for (const auto& bar : bars) anchors.push_back(bar.anchor);
    ScreenGroup group;
    group.center = mean_point(anchors);
    group.position = mean_point(points);
    group.bars = bars;
    group.association_error = py_sum(errors) / static_cast<double>(errors.size());  // (앱으로서 설명) 채택된 체력바들의 평균 오차. 진단 기록에 남겨 연관 품질을 확인한다.
    return group;
}

}  // namespace pi::decide
