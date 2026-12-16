// 전투 화면 좌표 계산 테스트(legacy/tests/test_battle_vision.py 중 판단 계층 몫: 체력바 연관·평균·선행 조준).
/*
 * [파일 개요] tests/decide/test_geometry.cpp
 * (앱으로서 설명) 전투 중 "어느 적 부대를 어디로 조준할지" 정하는 순수 좌표 계산(decide/geometry)을 시험한다.
 *   화면 판독이 찾은 체력바들 가운데 고른 적 부대의 것만 골라 평균을 내고, 커서를 내 쪽으로 lead_px 만큼 당긴다.
 * (개발지식을 위한 설명) 버스도 fixture 도 없는 가장 단순한 단위 테스트다. 입력값 → 함수 → 기대값만 본다.
 *   순수 함수(같은 입력이면 같은 출력, 부작용 없음)로 나눠 둔 덕분에 이렇게 쉽게 테스트할 수 있다는 점을 눈여겨본다.
 * (언어/문법 설명) Catch2 v3: TEST_CASE("설명") 하나가 테스트 하나다. REQUIRE 는 실패하면 그 테스트를 멈추고,
 *   CHECK 는 실패를 기록하고 계속 진행한다. 뒤 코드의 전제(값이 있음, 크기)는 REQUIRE, 나머지 값 비교는 CHECK 로 쓴다.
 */
#include <catch2/catch_test_macros.hpp>

#include "decide/geometry.hpp"
#include "helpers.hpp"

// (언어/문법 설명) using namespace 는 테스트 파일에서만 편의로 쓴다. 헤더에 쓰면 include 한 모든 파일의 이름이 섞인다.
using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;

// (언어/문법 설명) 이름 없는 namespace: 이 .cpp 안에서만 보이는 helper 를 둔다(다른 테스트 파일의 같은 이름과 충돌하지 않게).
namespace {

msg::HealthBar bar(int x, int y, int w, int h, double ax, double ay) { return msg::HealthBar{x, y, w, h, P(ax, ay)}; }

bool same_bar(const msg::HealthBar& a, const msg::HealthBar& b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h && a.anchor == b.anchor;
}

}  // namespace

// (앱으로서 설명) 적 부대 체력바만 골라야 한다. 내 캐릭터나 다른 부대 체력바를 조준하면 엉뚱한 곳을 공격한다.
TEST_CASE("bar association belongs to the selected enemy and not to another group") {
    const auto other = bar(584, 234, 105, 6, 640, 360);
    const auto own = bar(522, 238, 105, 6, 578, 360);
    const auto wanted = bar(650, 234, 105, 6, 702, 360);
    const msg::BattleScene scene{{other, own, wanted}, false};
    const auto match = visible_enemy_group(scene, P(117, 61), {P(121, 61)}, {P(113, 61), P(117, 61)}, kScale);
    // (언어/문법 설명) match 는 std::optional 이다. REQUIRE(match) 로 값이 있음을 먼저 확인해야 match-> 를 안전하게 쓸 수 있다.
    REQUIRE(match);
    REQUIRE(match->bars.size() == 1);
    CHECK(same_bar(match->bars[0], wanted));
}

// (앱으로서 설명) 같은 부대의 체력바가 여럿 보이면 그 평균을 조준 중심으로 쓴다.
TEST_CASE("aim center averages every visible enemy bar of the active group") {
    const auto near_me = bar(587, 371, 106, 6, 640, 500);
    const auto near_line = bar(677, 267, 106, 6, 730, 396);
    const msg::BattleScene scene{{near_me, near_line}, false};
    const auto match = visible_enemy_group(scene, P(117, 61), {P(117, 69.75), P(123, 63.25)}, {P(80, 56)}, kScale);
    REQUIRE(match);
    REQUIRE(match->bars.size() == 2);
    CHECK(same_bar(match->bars[0], near_me));
    CHECK(same_bar(match->bars[1], near_line));
    CHECK(match->center == P(685, 448));
}

// (앱으로서 설명) 조준점을 내 쪽으로 당기되(lead) 나를 지나치거나 게임 영역(240~1680)을 벗어나지 않는다.
TEST_CASE("lead uses desktop pixels toward me without passing me or the playfield") {
    CHECK(attack_cursor(P(200, 400), P(700, 400), 200) == msg::PointI{850, 600});
    CHECK(attack_cursor(P(680, 400), P(700, 400), 200) == msg::PointI{1020, 600});
    CHECK(attack_cursor(P(180, 200), P(190, 210), 0) == msg::PointI{285, 315});
    CHECK(attack_cursor(P(0, 0), P(200, 200), 200) == msg::PointI{240, 240});
    CHECK(attack_cursor(P(1300, 400), P(1119, 400), 200) == msg::PointI{1679, 600});
}

// (앱으로서 설명) 화면이 메뉴 등으로 가려졌거나(covered) 프레임이 없으면 조준하지 않는다.
TEST_CASE("covered or missing scenes never match a group") {
    msg::BattleScene covered{{bar(587, 371, 106, 6, 640, 500)}, true};
    // (언어/문법 설명) CHECK_FALSE(x) 는 x 가 거짓(빈 optional 포함)이어야 통과한다.
    CHECK_FALSE(visible_enemy_group(covered, P(117, 61), {P(117, 69.75)}, {}, kScale));
    CHECK_FALSE(visible_enemy_group(std::nullopt, P(117, 61), {P(117, 69.75)}, {}, kScale));
    msg::BattleScene open{{bar(587, 371, 106, 6, 640, 500)}, false};
    CHECK_FALSE(visible_enemy_group(open, P(117, 61), {}, {}, kScale));
}

// (앱으로서 설명) 사냥 대상 고르기: 거리가 같으면 우선순위(rank), 그것도 같으면 입력 순서로 정해 결과가 흔들리지 않게 한다.
TEST_CASE("nearest index breaks distance ties by rank and then by input order") {
    CHECK_FALSE(nearest_index(P(0, 0), {}));
    CHECK(nearest_index(P(0, 0), {{3, 4, 9}, {-3, 4, 2}, {0, 6, 0}}) == std::optional<std::size_t>(1));
    CHECK(nearest_index(P(0, 0), {{3, 4, 2}, {-3, 4, 2}}) == std::optional<std::size_t>(0));
    CHECK(nearest_index(P(0, 0), {{3, 4, 2}, {1, 1, 99}}) == std::optional<std::size_t>(1));
}
