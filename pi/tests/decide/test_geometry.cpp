// 전투 화면 좌표 계산 테스트(legacy/tests/test_battle_vision.py 중 판단 계층 몫: 체력바 연관·평균·선행 조준).
#include <catch2/catch_test_macros.hpp>

#include "decide/geometry.hpp"
#include "helpers.hpp"

using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;

namespace {

msg::HealthBar bar(int x, int y, int w, int h, double ax, double ay) { return msg::HealthBar{x, y, w, h, P(ax, ay)}; }

bool same_bar(const msg::HealthBar& a, const msg::HealthBar& b) {
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h && a.anchor == b.anchor;
}

}  // namespace

TEST_CASE("bar association belongs to the selected enemy and not to another group") {
    const auto other = bar(584, 234, 105, 6, 640, 360);
    const auto own = bar(522, 238, 105, 6, 578, 360);
    const auto wanted = bar(650, 234, 105, 6, 702, 360);
    const msg::BattleScene scene{{other, own, wanted}, false};
    const auto match = visible_enemy_group(scene, P(117, 61), {P(121, 61)}, {P(113, 61), P(117, 61)});
    REQUIRE(match);
    REQUIRE(match->bars.size() == 1);
    CHECK(same_bar(match->bars[0], wanted));
}

TEST_CASE("aim center averages every visible enemy bar of the active group") {
    const auto near_me = bar(587, 371, 106, 6, 640, 500);
    const auto near_line = bar(677, 267, 106, 6, 730, 396);
    const msg::BattleScene scene{{near_me, near_line}, false};
    const auto match = visible_enemy_group(scene, P(117, 61), {P(117, 69.75), P(123, 63.25)}, {P(80, 56)});
    REQUIRE(match);
    REQUIRE(match->bars.size() == 2);
    CHECK(same_bar(match->bars[0], near_me));
    CHECK(same_bar(match->bars[1], near_line));
    CHECK(match->center == P(685, 448));
}

TEST_CASE("lead uses desktop pixels toward me without passing me or the playfield") {
    CHECK(attack_cursor(P(200, 400), P(700, 400), 200) == msg::PointI{850, 600});
    CHECK(attack_cursor(P(680, 400), P(700, 400), 200) == msg::PointI{1020, 600});
    CHECK(attack_cursor(P(180, 200), P(190, 210), 0) == msg::PointI{285, 315});
    CHECK(attack_cursor(P(0, 0), P(200, 200), 200) == msg::PointI{240, 240});
    CHECK(attack_cursor(P(1300, 400), P(1119, 400), 200) == msg::PointI{1679, 600});
}

TEST_CASE("covered or missing scenes never match a group") {
    msg::BattleScene covered{{bar(587, 371, 106, 6, 640, 500)}, true};
    CHECK_FALSE(visible_enemy_group(covered, P(117, 61), {P(117, 69.75)}, {}));
    CHECK_FALSE(visible_enemy_group(std::nullopt, P(117, 61), {P(117, 69.75)}, {}));
    msg::BattleScene open{{bar(587, 371, 106, 6, 640, 500)}, false};
    CHECK_FALSE(visible_enemy_group(open, P(117, 61), {}, {}));
}

TEST_CASE("nearest index breaks distance ties by rank and then by input order") {
    CHECK_FALSE(nearest_index(P(0, 0), {}));
    CHECK(nearest_index(P(0, 0), {{3, 4, 9}, {-3, 4, 2}, {0, 6, 0}}) == std::optional<std::size_t>(1));
    CHECK(nearest_index(P(0, 0), {{3, 4, 2}, {-3, 4, 2}}) == std::optional<std::size_t>(0));
    CHECK(nearest_index(P(0, 0), {{3, 4, 2}, {1, 1, 99}}) == std::optional<std::size_t>(1));
}
