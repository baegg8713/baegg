// 색상 식별 모드의 대상 부대 연관과 조준점 계산입니다(new_battel_logic.md §5·§10~§13).
// 적 부대가 모두 같은 색이라 색만으로는 어느 부대인지 모르므로, 색 묶음을 미니맵으로 되돌려 추적 중인 대상 부대 점과 맞춘다.
// 조준 계산은 모든 값을 1920×1080 노트북 px 로 바꾼 뒤 한 좌표계에서 한다(미니맵 px 와 노트북 px 가 섞여 생긴 보정 오차를 없애려고).
#pragma once

#include <optional>
#include <vector>

#include "messages/frame.hpp"

namespace pi::decide {

// ColorGroup 은 대상 부대로 고른 색 묶음과 그 미니맵 위치입니다.
// 조준(화면 위치)과 진단·학습(미니맵 위치, 연관 오차)이 같은 결과를 쓰게 묶는다.
struct ColorGroup {
    msg::ColorCluster cluster;
    msg::PointF position;            // cluster.center 를 미니맵 px 로 되돌린 위치
    double association_error = 0;    // 대상 부대 점까지의 최소 거리(미니맵 px)
    bool relaxed = false;            // 엄격한 반경에서 못 찾아 완화 반경으로 고른 묶음(학습에 쓰지 않는다)
};

// visible_color_group 은 화면 색 묶음 중 대상 부대(group_points)에 속하는 것을 고릅니다(없으면 비어 있음).
// 묶음 밀도 중심을 미니맵으로 되돌려 대상 점과의 거리가 radius 이내이고, 내 부대·다른 부대 점이 그보다 1.2px 넘게 멀 때만 후보로 둔다.
//   후보가 여럿이면 픽셀이 가장 많은 묶음(부대 주력)을 고른다. camera 는 지금 시야 중심, scale 은 미니맵 1px 의 frame px 다.
// 엄격한 반경에서 못 찾으면 relaxed_radius 까지 넓혀, 같은 '다른 부대보다 확실히 대상 쪽' 조건을 만족하는 묶음 중 대상 점에 가장 가까운 것을 고른다.
//   미니맵 점 추적이나 시야 추정이 조금 어긋나도 눈앞의 대상을 치게 하되, 다른 부대와 애매하면 여전히 고르지 않는다.
std::optional<ColorGroup> visible_color_group(const std::optional<msg::ColorScene>& scene, const msg::PointF& camera,
                                              const std::vector<msg::PointF>& group_points,
                                              const std::vector<msg::PointF>& excluded, const msg::PointF& scale,
                                              double radius, double relaxed_radius = 0);

// robust_center 는 점들의 이상치를 뺀 중심입니다(축별 중앙값에서 먼 점을 빼고 나머지 평균, points 는 비어 있지 않아야 한다).
// 아군 10명 중 한둘이 떨어져 움직여도 조준 기준점이 끌려가지 않게, 배치 확정 때 아군 기준점을 정하는 데 쓴다(§1-3 '이상치 제거 후 중심').
//   거리가 max(3px, 중앙값 거리의 2.5배) 를 넘는 점을 이상치로 본다(미니맵 px).
msg::PointF robust_center(const std::vector<msg::PointF>& points);

// ColorAimInput 은 조준 계산에 들어가는 값입니다(위치는 frame px, 보정·거리는 노트북 px).
// 같은 타입(PointF·double) 인자가 많아 순서 실수를 필드 이름으로 막는다.
struct ColorAimInput {
    msg::PointF monster_frame;   // 색 묶음 밀도 중심
    msg::PointF ally_frame;      // 지금 시야로 투영한 아군 부대 중심(화면 밖일 수 있고, 자르지 않는다)
    msg::PointF map_center_frame;// 지금 시야로 투영한 전투 맵 정중앙
    double skin_dx = 0;          // 몬스터 X 보정
    double skin_dy = 0;          // 몬스터 Y 보정
    double ally_offset = 0;      // 아군 기준점을 맵 중앙 쪽으로 옮기는 거리
    double lead = 0;             // 몬스터 기준점에서 아군 쪽으로 당기는 조준 거리
};

// ColorAim 은 조준 계산 결과와 단계별 기준점입니다(모두 노트북 px).
// 조준이 틀렸을 때 어느 단계(몬스터 중심·아군 중심·직선·거리)가 틀렸는지 진단 이미지와 기록으로 가르려고 중간 값을 모두 남긴다(§14).
struct ColorAim {
    msg::PointF skin_center;     // 보정 전 몬스터 중심
    msg::PointF monster;         // 스킨 보정 뒤 몬스터 기준점 M'
    msg::PointF ally_raw;        // 보정 전 아군 기준점 A
    msg::PointF ally;            // 맵 중앙 쪽 보정 뒤 아군 기준점 A'
    msg::PointI aim;             // 최종 마우스 좌표 P
    double distance = 0;         // |A' − M'|
    double applied_lead = 0;     // |P − M'| (전투 화면 경계에 닿으면 설정값보다 짧다)
    double line_error = 0;       // P 와 직선 M'A' 사이 수직 거리(정수 반올림 때문에 0~1px)
    bool toward_ally = true;     // P 가 M' 에서 A' 쪽(반대쪽이 아님)에 있는지
};

// solve_color_aim 은 §12 의 순서(스킨 보정 → 아군 보정 → 방향 벡터 → 거리 적용)로 조준점을 구합니다.
// 아군 기준점이 화면 밖이어도 자르지 않고 그대로 써서 조준선 기울기를 지키고, 화면 경계 제한은 마지막에 선분을 따라 거리를 줄여서 한다.
ColorAim solve_color_aim(const ColorAimInput& input);

}  // namespace pi::decide
