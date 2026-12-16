/*
 * [파일 개요: decide/geometry.hpp]
 * (앱으로서 설명) 판단 계층의 "기하 계산" 도구 상자입니다. 두 곳에서 씁니다.
 *   1) 필드 사냥(Hunter): 내 캐릭터에서 가장 가까운 몬스터 고르기(nearest_index).
 *   2) 전투(BattleCamera): 미니맵 점 ↔ 화면(프레임) 좌표 변환, 화면 체력바 중 노릴 적 부대 가려내기
 *      (visible_enemy_group), 적 부대 중앙에서 내 쪽으로 당긴 조준점 계산(attack_cursor → lead_cursor).
 *   좌표계가 세 가지 섞입니다: 미니맵 ROI px(219×110), 프레임 px(노트북이 보낸 1280×720 JPEG),
 *   데스크톱 px(1920×1080, HID 절대좌표의 기준). 함수 이름·인자 설명이 어느 좌표계인지 알려 줍니다.
 * (개발지식을 위한 설명) 모두 상태 없는 순수 함수라 입력만으로 결과가 정해지고, Python 원본과 같은 값을 내야
 *   골든 테스트(tests/data/decide)를 통과합니다. 그래서 반올림·거리 계산은 pyfmt.hpp 의 Python 호환 함수를 씁니다.
 * (언어/문법 설명) 구조체(struct)로 값 묶음을 정의하고, 자유 함수(free function)로 계산을 제공합니다(클래스 없음).
 */
// 대상 선택·조준점·화면 좌표 변환의 순수 계산입니다.
// 원본: legacy/pi_app/algorithms.py(nearest_index, lead_cursor), legacy/native/decision_math.cpp,
//       legacy/pi_app/battle_vision.py(project_target, visible_enemy_group, attack_cursor, desktop_cursor, in_playfield, mean_point).
// 좌표계: 미니맵 점은 미니맵 ROI px, 체력바·투영점은 1280×720 프레임 px, 조준 결과는 1920×1080 데스크톱 px.
#pragma once

#include <cstddef>  // (언어/문법 설명) std::size_t: 크기·인덱스용 부호 없는 정수 타입.
#include <optional>
#include <tuple>
#include <vector>  // (언어/문법 설명) std::vector: 크기가 바뀌는 연속 메모리 배열(동적 배열).

#include "messages/common.hpp"  // (언어/문법 설명) msg::PointF(실수 좌표)·PointI(정수 좌표) 같은 공용 값 타입이 messages 계층에 있다.
#include "messages/frame.hpp"

namespace pi::decide {

/*
 * (앱으로서 설명) 필드 사냥에서 우클릭 후보 몬스터 하나를 나타냅니다. rank 에는 객체 ID 를 넣어
 *   거리가 같을 때 매 틱 같은 몬스터를 고르게 합니다(틱마다 대상이 바뀌면 커서가 왔다갔다 함).
 * (개발지식을 위한 설명) 결정적(deterministic) 정렬을 위한 tie-breaker(동점 해소 키) 패턴입니다.
 */
// NearestCandidate 는 가장 가까운 대상 고르기의 후보 하나(x, y, 보조 순위)입니다.
// 거리가 같을 때 보조 순위(필드에서는 객체 ID)로 정해 매 틱 같은 대상을 고르게 하려고 순위를 함께 둡니다.
struct NearestCandidate {
    double x = 0;  // (언어/문법 설명) 멤버 기본값(default member initializer): 생성 시 따로 안 주면 0 으로 시작.
    double y = 0;
    double rank = 0;
};

/*
 * (앱으로서 설명) 후보 중 origin(보통 내 캐릭터 위치)에 가장 가까운 것의 인덱스를 돌려줍니다.
 * (개발지식을 위한 설명) 선형 탐색 O(n) 최솟값 찾기. 비교 키는 (거리, rank, 입력 순서)의 사전식 순서입니다.
 *   거리는 Python math.dist 와 비트 단위로 같은 값이 나오도록 py_dist 로 계산합니다(부동소수점 결과가 다르면
 *   동점 판정이 달라져 골든과 어긋남).
 * (언어/문법 설명) 결과가 없을 수 있어(후보 0개) std::optional<std::size_t> 를 돌려줍니다.
 */
// nearest_index 는 origin 에 가장 가까운 후보의 위치를 돌려줍니다(없으면 비어 있음).
// 비교 순서는 (거리, 보조 순위, 입력 순서)이고, 거리는 CPython math.dist 와 같은 값이다(Python fallback 구현 기준).
std::optional<std::size_t> nearest_index(const msg::PointF& origin, const std::vector<NearestCandidate>& candidates);

// PlayfieldBounds 는 (left, top, right, bottom) 경계입니다(right·bottom 제외).
// 조준점이 전투 화면 밖으로 나가지 않게 lead_cursor 에 넘기는 값이다.
struct PlayfieldBounds {
    double left = 0, top = 0, right = 0, bottom = 0;
};

/*
 * (앱으로서 설명) 전투에서 적 부대를 클릭할 조준점을 계산합니다. 적 부대 중심을 그대로 찍지 않고
 *   내 부대 쪽으로 lead 픽셀만큼 당긴 지점을 고릅니다(설정의 lead_px). 결과는 HID 로 보낼 데스크톱 정수 좌표입니다.
 * (개발지식을 위한 설명) 벡터 v = own - target 방향으로 t 비율만큼 이동합니다(target + v·t).
 *   t 는 lead/거리 로 시작하되 1(내 부대 중심)을 넘지 않고, 각 축에서 화면 경계(bounds)를 넘지 않는 값으로 줄입니다.
 *   거리는 데스크톱 단위로 재서 lead(데스크톱 px)와 단위를 맞춥니다 - 단위(차원) 일치는 좌표 계산 버그의 단골 원인.
 */
// lead_cursor 는 target 에서 own 쪽으로 lead(데스크톱 px)만큼 당긴 점을 데스크톱 정수 좌표로 돌려줍니다.
// 적 부대 중앙을 그대로 찍지 않고 내 쪽 가장자리를 노리려는 선행 조준점이다. 당김은 own 과 bounds 를 넘지 않는다.
// own·target·bounds 는 프레임 px, scales 는 축별 프레임→데스크톱 배율이다.
msg::PointI lead_cursor(const msg::PointF& own, const msg::PointF& target, double lead, const msg::PointF& scales,
                        const PlayfieldBounds& bounds);

/*
 * (앱으로서 설명) 전투 화면에서 클릭해도 되는 영역(아래 미니맵·UI 띠, 좌우 레터박스 제외)입니다.
 * (언어/문법 설명) extern const: 여기서는 선언만 하고 정의(값)는 geometry.cpp 한 곳에 둡니다.
 *   헤더에 정의하면 include 한 .cpp 마다 별도 사본이 생기거나 링크 충돌이 날 수 있어 분리합니다.
 */
// kPlayfield 는 전투 화면 영역(battle_vision.PLAYFIELD)입니다.
// 하단 미니맵·UI 띠와 좌우 레터박스 위를 조준하지 않게 하는 경계다.
extern const PlayfieldBounds kPlayfield;

/*
 * (앱으로서 설명) 미니맵의 한 점(적 부대 위치)을 지금 화면(프레임)의 어디쯤인지로 옮깁니다. 미니맵의 흰 사각형은
 *   현재 보고 있는 시야이고 그 중심(camera)이 프레임 중심(640,360)에 대응합니다.
 * (개발지식을 위한 설명) 선형 변환: frame = 프레임중심 + (point - camera) × 배율(설정 viewport_scale_x·y).
 *   역변환은 visible_enemy_group 안에서 화면 → 미니맵 방향으로 씁니다.
 */
// project_target 은 미니맵 점을 현재 시야(흰 사각형 중심 camera) 기준 프레임 좌표로 옮깁니다.
// 조준 기준점(아군)과 화면 밖 대상의 위치를 프레임에서 다루려고 둡니다. 결과는 프레임 범위를 벗어날 수 있다.
// scale 은 미니맵 1px 의 프레임 px(설정 viewport_scale_x·y)다. 전투마다 비율이 달라 상수로 두지 않는다.
msg::PointF project_target(const msg::PointF& camera, const msg::PointF& point, const msg::PointF& scale);

// toward 는 from 에서 to 쪽으로 distance 만큼 옮긴 점입니다(to 를 넘지 않는다).
// 아군 기준점을 맵 중앙 쪽으로 정해진 거리만큼 보정하는 데 쓴다. 거리가 0 이하이면 from 그대로다.
msg::PointF toward(const msg::PointF& from, const msg::PointF& to, double distance);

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

/*
 * (앱으로서 설명) 화면에 보이는 체력바들 중 "지금 노리는 적 부대"에 속한다고 판단한 것들의 요약입니다.
 *   center(화면 좌표)는 조준점 계산에, position(미니맵 좌표)은 부대 추적 갱신에 씁니다.
 */
// ScreenGroup 은 대상 부대로 묶인 화면 체력바의 요약입니다(battle_vision.ScreenGroup).
// center 는 몬스터 중심(anchor) 평균(프레임 px), position 은 그 점들의 미니맵 평균, association_error 는 미니맵 px 평균 오차다.
struct ScreenGroup {
    msg::PointF center;
    msg::PointF position;
    std::vector<msg::HealthBar> bars;
    double association_error = 0;
};

/*
 * (앱으로서 설명) 전투 중 "이 체력바들이 우리가 칠 적 부대다"를 가려냅니다. 화면에는 내 부대와 다른 적 부대의
 *   체력바도 같이 보이므로, 각 체력바 발밑점을 미니맵 좌표로 역투영해 대상 부대 점(group_points)과의 거리로
 *   소속을 정합니다. 연합 반경(kAssociationRadius) 안이고, 제외 점(excluded)보다 확실히(1.2px 이상) 더 가까울 때만 채택.
 * (개발지식을 위한 설명) 데이터 연관(data association) 문제의 최근접 이웃 + 여유(margin) 판정입니다.
 *   애매하면 버리는 보수적 설계라 엉뚱한 부대를 공격하는 실수를 줄입니다.
 */
// visible_enemy_group 은 화면 체력바 중 대상 부대(group_points)에 속하는 것만 골라 요약합니다(없으면 비어 있음).
// 화면에 내 부대·다른 부대 체력바도 보이므로 미니맵 점과의 거리로 소속을 가려야 엉뚱한 부대를 치지 않는다.
// camera 는 흰 사각형 중심(미니맵 px), excluded 는 내 부대·다른 부대 점, scale 은 project_target 과 같은 배율이다.
std::optional<ScreenGroup> visible_enemy_group(const std::optional<msg::BattleScene>& scene, const msg::PointF& camera,
                                               const std::vector<msg::PointF>& group_points,
                                               const std::vector<msg::PointF>& excluded, const msg::PointF& scale);

}  // namespace pi::decide
