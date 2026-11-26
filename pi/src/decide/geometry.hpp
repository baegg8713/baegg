// 대상 선택·조준점·화면 좌표 변환의 순수 계산입니다.
// 원본: legacy/pi_app/algorithms.py(nearest_index, lead_cursor), legacy/native/decision_math.cpp,
//       legacy/pi_app/battle_vision.py(project_target, visible_enemy_group, attack_cursor, desktop_cursor, in_playfield, mean_point).
// 좌표계: 미니맵 점은 미니맵 ROI px, 체력바·투영점은 1280×720 프레임 px, 조준 결과는 1920×1080 데스크톱 px.
#pragma once

#include <cstddef>
#include <optional>
#include <tuple>
#include <vector>

#include "messages/common.hpp"
#include "messages/frame.hpp"

namespace pi::decide {

// NearestCandidate 는 가장 가까운 대상 고르기의 후보 하나(x, y, 보조 순위)입니다.
// 거리가 같을 때 보조 순위(필드에서는 객체 ID)로 정해 매 틱 같은 대상을 고르게 하려고 순위를 함께 둡니다.
struct NearestCandidate {
    double x = 0;
    double y = 0;
    double rank = 0;
};

// nearest_index 는 origin 에 가장 가까운 후보의 위치를 돌려줍니다(없으면 비어 있음).
// 비교 순서는 (거리, 보조 순위, 입력 순서)이고, 거리는 CPython math.dist 와 같은 값이다(Python fallback 구현 기준).
std::optional<std::size_t> nearest_index(const msg::PointF& origin, const std::vector<NearestCandidate>& candidates);

// PlayfieldBounds 는 (left, top, right, bottom) 경계입니다(right·bottom 제외).
// 조준점이 전투 화면 밖으로 나가지 않게 lead_cursor 에 넘기는 값이다.
struct PlayfieldBounds {
    double left = 0, top = 0, right = 0, bottom = 0;
};

// lead_cursor 는 target 에서 own 쪽으로 lead(데스크톱 px)만큼 당긴 점을 데스크톱 정수 좌표로 돌려줍니다.
// 적 부대 중앙을 그대로 찍지 않고 내 쪽 가장자리를 노리려는 선행 조준점이다. 당김은 own 과 bounds 를 넘지 않는다.
// own·target·bounds 는 프레임 px, scales 는 축별 프레임→데스크톱 배율이다.
msg::PointI lead_cursor(const msg::PointF& own, const msg::PointF& target, double lead, const msg::PointF& scales,
                        const PlayfieldBounds& bounds);

// kPlayfield 는 전투 화면 영역(battle_vision.PLAYFIELD)입니다.
// 하단 미니맵·UI 띠와 좌우 레터박스 위를 조준하지 않게 하는 경계다.
extern const PlayfieldBounds kPlayfield;

// project_target 은 미니맵 점을 현재 시야(흰 사각형 중심 camera) 기준 프레임 좌표로 옮깁니다.
// 화면 밖 대상도 어느 쪽 화살표를 누를지 정하려면 위치를 예측해야 해서 둡니다. 결과는 프레임 범위를 벗어날 수 있다.
msg::PointF project_target(const msg::PointF& camera, const msg::PointF& point);

// desktop_cursor 는 프레임 좌표를 데스크톱 정수 좌표로 늘립니다(round(pixel × 1920 / 1280)).
// HID 마우스와 같은 단위로 진단 기록을 남기려고 둡니다.
msg::PointI desktop_cursor(const msg::PointF& point);

// attack_cursor 는 대상에서 내 부대 쪽으로 lead_px 당긴 조준점(데스크톱)을 돌려줍니다.
// 프레임→데스크톱 배율(1.5, 1.5)과 전투 화면 경계를 한 곳에서 정해 lead_px 가 설정값 그대로 적용되게 한다.
msg::PointI attack_cursor(const msg::PointF& own, const msg::PointF& target, double lead_px);

// in_playfield 는 프레임 좌표가 전투 화면 영역 안(오른쪽·아래 제외)인지 돌려줍니다.
// UI 패널 위 발밑점을 대상으로 삼지 않게 미리 거르는 데 쓴다.
bool in_playfield(const msg::PointF& point);

// mean_point 는 점들의 축별 산술 평균입니다(Python sum 보정 합 / 개수).
// 부대를 점 하나로 다룰 때 쓴다. points 는 비어 있지 않아야 한다(호출자가 보장).
msg::PointF mean_point(const std::vector<msg::PointF>& points);

// ScreenGroup 은 대상 부대로 묶인 화면 체력바의 요약입니다(battle_vision.ScreenGroup).
// center 는 발밑점 평균(프레임 px), position 은 그 점들의 미니맵 평균, association_error 는 미니맵 px 평균 오차다.
struct ScreenGroup {
    msg::PointF center;
    msg::PointF position;
    std::vector<msg::HealthBar> bars;
    double association_error = 0;
};

// visible_enemy_group 은 화면 체력바 중 대상 부대(group_points)에 속하는 것만 골라 요약합니다(없으면 비어 있음).
// 화면에 내 부대·다른 부대 체력바도 보이므로 미니맵 점과의 거리로 소속을 가려야 엉뚱한 부대를 치지 않는다.
// camera 는 흰 사각형 중심(미니맵 px), excluded 는 내 부대·다른 부대 점이다.
std::optional<ScreenGroup> visible_enemy_group(const std::optional<msg::BattleScene>& scene, const msg::PointF& camera,
                                               const std::vector<msg::PointF>& group_points,
                                               const std::vector<msg::PointF>& excluded);

}  // namespace pi::decide
