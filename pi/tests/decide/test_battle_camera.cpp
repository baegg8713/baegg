// BattleCamera 시나리오 테스트(legacy/tests/test_battle_camera.py BattleCameraTests 를 옮긴 것).
// 관측·장면을 직접 넣고, 입력 결과는 input_submitted·deliver 로 흉내 낸다(Python Future.set_result).
/*
 * [파일 개요] tests/decide/test_battle_camera.cpp
 * (앱으로서 설명) 전투 자동화의 핵심인 BattleCamera(전투 계획 상태 기계)를 시험한다.
 *   시작 시퀀스(q, 6, 내 쪽 안쪽 우클릭) → 대상 부대마다 시계 방향으로: 시점 이동(화살표) → 조준 공격(e) → 복귀 → 퇴각(Esc→클릭→Enter).
 *   화면이 안 보이면 화살표로 시점을 옮기며 이동 속도를 배우고, 6초 무진척·16초 제한이면 퇴각한다.
 * (개발지식을 위한 설명) 버스 없이 BattleCamera 객체 하나를 직접 몬다. Battle 도구가 "입력 제출(submit) → 결과 전달(finish)"을
 *   흉내 내고, 관측(obs: 미니맵 점)·장면(actor_at: 체력바)·퇴각 화면(view)을 직접 만들어 next() 에 넣는다.
 *   상태 기계 테스트의 기본: (현재 상태 + 입력 + 시각) → 다음 행동(시퀀스 또는 없음)을 한 단계씩 확인한다.
 *   나오는 시퀀스는 validate(=common::validate_sequence)로 실제 HID 가 받을 수 있는 형식인지도 검사한다.
 * (언어/문법 설명) Catch::Approx 는 부동소수 근사 비교 도구다: CHECK(x == Approx(0.3)).
 */
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <set>

#include "common/sequence.hpp"
#include "decide/battle_camera.hpp"
#include "decide/battle_inputs.hpp"
#include "decide/errors.hpp"
#include "decide/geometry.hpp"
#include "decide/pyfmt.hpp"
#include "helpers.hpp"

using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;
using Catch::Approx;

namespace {

// Battle 은 설정과 계획을 함께 들고 있는 테스트 도구입니다(Python battle_camera(key, now): lead_px=0).
// (개발지식을 위한 설명) Battle 은 BattleCamera 와 설정·제출 id 를 묶은 테스트 전용 운전석이다. lead_px=0 으로 조준 계산을 단순하게 만든다.
struct Battle {
    BattleInputs settings;
    // (언어/문법 설명) unique_ptr: 단독 소유 스마트 포인터. Battle 이 사라지면 BattleCamera 도 자동으로 지워진다.
    std::unique_ptr<BattleCamera> plan;
    std::int64_t next_id = 0;

    // (언어/문법 설명) explicit 생성자: Battle b = 3.0; 같은 암묵적 변환을 막는다.
    explicit Battle(double now, bool zero_lead = true) {
        settings.data["hp_offset_px"] = 180; // 테스트 체력바 아래 120 프레임 px
        if (zero_lead)
            for (auto& target : settings.data["targets"]) target["lead_px"] = 0;
        plan = std::make_unique<BattleCamera>(BattleKey{1, 1, 1}, now, settings);
    }
    // (언어/문법 설명) operator-> 오버로드: battle->x 라고 쓰면 plan->x 로 전달되어 BattleCamera 멤버를 바로 쓸 수 있다.
    BattleCamera* operator->() { return plan.get(); }
    std::int64_t submit() {
        plan->input_submitted(++next_id);
        return next_id;
    }
    void finish(const msg::SequenceResult& result) { REQUIRE(plan->deliver(next_id, result)); }
    // start 는 시작 시퀀스를 받고 50ms 뒤 끝난 것으로 처리한다(엔진은 모든 입력의 완료를 알려 준다).
    std::optional<json> start(double now) {
        auto sequence = plan->next_sequence(std::nullopt, now, true, true, std::nullopt, std::nullopt);
        if (!sequence) return sequence;
        submit();
        plan->input_finished_at = now + .05;
        finish(ok_result());
        return sequence;
    }
    std::optional<json> next(std::optional<Observation> observation, double now,
                             std::optional<msg::BattleScene> scene = std::nullopt, bool mouse_ready = true,
                             std::optional<RetreatView> retreat = std::nullopt) {
        return plan->next_sequence(observation, now, mouse_ready, true, retreat, scene);
    }
};

json pulse(const char* arrow, long long hold = 50) { return arrow_pulse(arrow, hold); }

RetreatView view(double stamp, msg::RetreatOverlay overlay) { return RetreatView{stamp, overlay}; }

// (언어/문법 설명) using 별칭: 긴 타입 이름에 짧은 이름을 붙인다(typedef 의 현대식 표현).
using Groups = std::vector<std::pair<int, std::vector<msg::PointF>>>;

void validate(const json& steps) { common::validate_sequence(steps, 1920, 1080); }

}  // namespace

// (앱으로서 설명) 대상 점이 흰 사각형(사방 15% 여유를 뺀 안쪽)에 있으면 움직이지 않고, 밖이면 들어올 만큼 축마다 화살표를 고른다.
TEST_CASE("plan_view_move moves only until the target dots are inside the white box margin") {
    const ViewMoveInput input{.15, 50, 15.5 / 16.0};
    CHECK(plan_view_move(P(117, 61), {P(117, 61)}, {}, {}, input).empty());
    // 안쪽 반폭은 가로 32×0.7=22.4, 세로 22.5×0.7=15.75 px 다. 경계 바로 안은 움직이지 않는다.
    CHECK(plan_view_move(P(117, 61), {P(139, 76)}, {}, {}, input).empty());
    // 속도를 모르면 설정 시간(pan_ms)으로 한 번 재 본다. 가로·세로가 모두 밖이면 두 화살표를 함께 누른다.
    CHECK(plan_view_move(P(176, 61), {P(117, 86)}, {}, {}, input) ==
          std::vector<ApproachMove>{{"left", 50, std::nullopt}, {"down", 50, std::nullopt}});
}

// (앱으로서 설명) 누를 시간은 남은 거리 / 학습 속도다. 경계에서 안쪽 폭의 절반만큼 더 들어가게 잡고, 한 축 속도만 알면 배율 비로 다른 축을 추정한다.
TEST_CASE("plan_view_move holds each arrow for the distance over the learned rate") {
    const ViewMoveInput input{.15, 50, 15.5 / 16.0};
    // 가로: 점 117, 시점 176 → 오른쪽 경계 밖으로 59-22.4=36.6px, 안쪽으로 11.2px 더 → 47.8px / 0.1 = 478ms.
    // 세로: 86-61-15.75=9.25px + 7.875px = 17.125px / (0.1×15.5/16) = 177ms.
    const auto moves = plan_view_move(P(176, 61), {P(117, 86)}, {{"left", .1}}, {}, input);
    REQUIRE(moves.size() == 2);
    CHECK(moves[0].arrow == "left");
    CHECK(moves[0].hold_ms == 478);
    CHECK(moves[1].arrow == "down");
    CHECK(moves[1].hold_ms == 177);
    // 막힌 방향(맵 끝)은 누르지 않는다.
    CHECK(plan_view_move(P(176, 61), {P(117, 86)}, {{"left", .1}}, {"left"}, input) ==
          std::vector<ApproachMove>{{"down", 177, .1 * 15.5 / 16.0}});
    // 너무 먼 거리는 상한(1500ms)에서 끊고 다음 프레임에서 다시 계산한다.
    CHECK(plan_view_move(P(176, 61), {P(20, 61)}, {{"left", .01}}, {}, input).at(0).hold_ms == kMaxPanMs);
}

// (앱으로서 설명) 부대가 안쪽 영역보다 넓게 퍼져 있으면 전부 넣을 수 없으므로 부대 중앙만 넣는다.
TEST_CASE("plan_view_move centers a group wider than the inner box") {
    const ViewMoveInput input{.15, 50, 1};
    CHECK(plan_view_move(P(117, 61), {P(90, 61), P(144, 61)}, {}, {}, input).empty());
    const auto moves = plan_view_move(P(117, 61), {P(130, 61), P(184, 61)}, {{"right", .1}}, {}, input);
    REQUIRE(moves.size() == 1);
    CHECK(moves[0].arrow == "right");
}

// (앱으로서 설명) 두 화살표는 긴 쪽을 먼저 누르고 짧은 쪽을 먼저 떼어, 둘 다 각자의 시간만큼 눌린다(대각선 이동).
TEST_CASE("arrow_press holds two arrows together for their own durations") {
    CHECK(arrow_press({{"left", 80, std::nullopt}}) == arrow_pulse("left", 80));
    const json chord = arrow_press({{"down", 177, std::nullopt}, {"left", 478, std::nullopt}});
    CHECK(chord == json::array({json{{"keydown", "left"}}, json{{"wait", 10}}, json{{"keydown", "down"}},
                                json{{"wait", 177}}, json{{"keyup", "down"}}, json{{"wait", 291}},
                                json{{"keyup", "left"}}}));
    validate(chord);
    validate(arrow_press({{"down", 100, std::nullopt}, {"left", 100, std::nullopt}}));
}

// (앱으로서 설명) 시작 시퀀스에서 화살표를 누르고 있던 시간만 화살표별로 모은다(한 번 누름 keyboard 는 세지 않는다).
TEST_CASE("arrow_holds sums the time each arrow was held") {
    CHECK(arrow_holds(opening_steps(3)) == std::vector<ApproachMove>{{"left", 100, std::nullopt}});
    const json steps = json::array({json{{"keydown", "up"}}, json{{"wait", 40}}, json{{"keyboard", "left"}},
                                    json{{"wait", 20}}, json{{"keyup", "up"}}, json{{"wait", 5}},
                                    json{{"keydown", "up"}}, json{{"wait", 30}}, json{{"keyup", "up"}}});
    CHECK(arrow_holds(steps) == std::vector<ApproachMove>{{"up", 90, std::nullopt}});
}

// (앱으로서 설명) 전투 시작 시퀀스: q, 6 을 누른 뒤 내 진영 안쪽 지점을 우클릭한다.
TEST_CASE("startup sequence presses q and six then right clicks the inward point of my side") {
    const std::map<int, std::pair<int, int>> points{{3, {760, 540}}, {6, {960, 340}}, {9, {1160, 540}}, {12, {960, 740}}};
    for (const auto& [me, xy] : points) {
        Battle battle(1);
        const int enemy = me != 9 ? 9 : 3;
        const auto center = P(117, 61);
        battle->set_pattern(me, {enemy}, {center}, obs(1, center));
        const auto sequence = battle.next(std::nullopt, 1);
        REQUIRE(sequence);
        validate(*sequence);
        const std::map<int, std::string> inward{{3, "left"}, {6, "up"}, {9, "right"}, {12, "down"}};
        CHECK(sequence->at(1) == json{{"wait", 100}});
        CHECK(non_wait(*sequence) == json::array({json{{"keydown", inward.at(me)}}, json{{"keyup", inward.at(me)}},
                                                  json{{"goto", {{"x", xy.first}, {"y", xy.second}}}},
                                                  json{{"keyboard", "q"}}, json{{"keyboard", "6"}},
                                                  json{{"goto", {{"x", xy.first}, {"y", xy.second}}}},
                                                  json{{"click", 1}}}));
    }
}

TEST_CASE("an opening without a camera center never sends an inward recovery on fresh frames") {
    for (auto [side, arrow] : std::map<int, std::string>{{3, "left"}, {6, "up"}, {9, "right"}, {12, "down"}}) {
        Battle battle(1);
        battle->set_pattern(side, {side == 6 ? 3 : 6}, {P(175, 61)}, obs(1, std::nullopt));
        REQUIRE(battle.start(1));
        battle.submit();
        battle.finish(ok_result());
        CHECK_FALSE(battle.next(obs(1.1, std::nullopt), 1.2));
        CHECK_FALSE(battle.next(obs(1.3, std::nullopt), 1.3));
        CHECK_FALSE(battle.next(obs(1.3, std::nullopt), 1.55));
        CHECK_FALSE(battle.next(obs(1.55, std::nullopt), 1.55));
        CHECK_FALSE(battle.next(obs(1.8, std::nullopt), 1.8));
        CHECK_FALSE(battle.next(obs(2.2, std::nullopt), 2.2));
        CHECK(battle->stalled(7.1));
    }
}

// (앱으로서 설명) 공격 순서는 내 쪽에서 시계 방향이고 정반대 부대는 마지막이다.
TEST_CASE("attack order is clockwise from my side with the opposite group last") {
    struct Case {
        int me;
        std::vector<int> groups, expected;
    };
    for (const Case& c : {Case{3, {12, 9, 6}, {6, 12, 9}}, Case{6, {3, 9, 12}, {9, 3, 12}}, Case{9, {3, 6, 12}, {12, 6, 3}},
                          Case{12, {9, 6, 3}, {3, 9, 6}}, Case{3, {12, 6}, {6, 12}}, Case{6, {12, 3}, {3, 12}}}) {
        Battle battle(1);
        battle->set_pattern(c.me, c.groups, {});
        REQUIRE(battle->groups);
        CHECK(*battle->groups == c.expected);
    }
}

// (앱으로서 설명) 화살표 입력 뒤의 새 프레임으로 이동량을 재고, 배운 속도로 남은 거리를 한 번에 누른다(맵 축척이 다르면 다시 배운다).
TEST_CASE("camera uses fresh feedback frames and presses the remaining distance with the learned rate") {
    for (double displacement : {4.0, 8.0}) {
        Battle battle(1);
        const auto center = P(117, 80);
        const Groups points{{12, {P(117, 40)}}};
        battle->set_pattern(6, {12}, {center}, obs(1, center, points));
        battle.start(1);
        // 점이 흰 사각형 위로 벗어났다(안쪽 반높이 15.75px). 속도를 모르니 pan_ms(50) 로 재 본다.
        CHECK(battle.next(obs(2, center, points), 2) == pulse("up"));
        CHECK(battle->movement_rates().empty());
        battle.submit();
        const auto after = P(117, 80 - displacement);
        CHECK_FALSE(battle.next(obs(2.05, after, points), 2.05));
        battle->input_finished_at = 2.11;
        battle.finish(ok_result());
        // 입력 완료 직후(kCameraSettle 안) 프레임은 재지 않는다.
        CHECK_FALSE(battle.next(obs(2.12, after, points), 2.12));
        // 남은 거리 = 40-(80-d)+15.75 → 안쪽으로 7.875 더: (24.25-d+7.875) / (d/50).
        const long long remaining = std::llround((32.125 - displacement) / (displacement / 50));
        CHECK(battle.next(obs(2.2, after, points), 2.2) == pulse("up", remaining));
        CHECK(battle->last_feedback["sample_px_per_ms"].get<double>() == displacement / 50);
        CHECK(battle->last_feedback["sample_px_per_press"].get<double>() == displacement);
        battle.submit();
        battle->input_finished_at = 2.41;
        battle.finish(ok_result());
        const auto inside = P(117, 42);
        CHECK(battle.next(obs(2.5, inside, points), 2.5, actor_at()) == attack_at());
    }
}

// (앱으로서 설명) 피드백 프레임은 적 부대 위치를 갱신하지만 처음 정한 내 중심은 유지한다.
TEST_CASE("feedback frame updates the group but keeps the opening own center") {
    Battle battle(1);
    const auto before = P(117, 80);
    const Groups opening{{6, {before}}, {12, {P(117, 61)}}};
    battle->set_pattern(6, {12}, {before}, obs(1, before, opening));
    battle.start(1);
    CHECK(battle.next(obs(2, before, opening), 2) == pulse("up"));
    battle.submit();
    battle->input_finished_at = 2.15;
    battle.finish(ok_result());
    const Groups updated{{6, {P(117, 79)}}, {12, {P(118, 64)}}};
    CHECK(battle.next(obs(2.2, P(117, 72), updated), 2.2, actor_at(656, 232)) == attack_at(984, 348));
    CHECK(battle->last_aim["live_group_points"] == json::array({json::array({118.0, 64.0})}));
    CHECK(battle->last_aim["target"][0].get<double>() == Approx(118).margin(.1));
    CHECK(battle->last_aim["own_center"] == point_json(before));
    CHECK(battle->allies == std::vector<msg::PointF>{P(117, 79)});
}

// (앱으로서 설명) 화살표를 눌러도 화면이 움직이지 않으면 다른 축으로 바꾸고 속도 0 을 배우지 않는다.
TEST_CASE("no camera movement blocks the pressed arrows and does not learn a zero rate") {
    Battle battle(1);
    const auto center = P(175, 61), target = P(117, 85);
    const Groups points{{6, {target}}};
    battle->set_pattern(3, {6}, {center}, obs(1, center, points));
    battle.start(1);
    // 가로·세로 모두 벗어나 왼쪽·아래를 함께 누른다(대각선).
    const json chord = arrow_press({{"left", 50, std::nullopt}, {"down", 50, std::nullopt}});
    CHECK(battle.next(obs(2, center, points), 2) == chord);
    battle.submit();
    battle->input_finished_at = 2.11;
    battle.finish(ok_result());
    // 0.24초까지는 늦은 렌더링일 수 있어 기다린다.
    CHECK_FALSE(battle.next(obs(2.2, center, points), 2.2));
    // 그 뒤에도 그대로면 두 방향을 막힘으로 보고(맵 끝), 막힌 방향은 다시 누르지 않는다.
    CHECK_FALSE(battle.next(obs(2.4, center, points), 2.4));
    CHECK(battle->blocked_arrows == std::set<std::string>{"down", "left"});
    CHECK(battle->movement_rates().empty());
    CHECK(battle->last_feedback["sample_px_per_ms"].is_null());
}

// (앱으로서 설명) 공격이 중간에 실패하면 남은 대기만 다시 보내고 e(공격 키)를 두 번 보내지 않는다.
TEST_CASE("attack retry keeps the remaining wait and does not resend e") {
    const json returning = json::array({json{{"keyboard", "3"}}, json{{"wait", 50}}, json{{"keyboard", "3"}}});
    for (int completed : {3, 4}) {
        json expected = returning;
        if (completed == 3) expected.insert(expected.begin(), json{{"wait", 2000}});
        Battle battle(1);
        const Groups points{{3, {P(140, 61)}}, {12, {P(117, 30)}}};
        battle->set_pattern(6, {3, 12}, {P(60, 61)}, obs(1, P(60, 61), points));
        battle.start(1);
        CHECK(battle.next(obs(2, P(140, 61), points), 2, actor_at()) == attack_at(960, 540, true));
        battle.submit();
        battle.finish(failed_result(completed));
        CHECK(battle.next(std::nullopt, 3) == expected);
        CHECK(battle->index == 0);
    }
}

// (앱으로서 설명) 키를 뗄 때 실패했어도 이미 수락된 누름은 다시 보내지 않는다.
TEST_CASE("attack retry does not repeat a press accepted before the keyup failed") {
    Battle battle(0);
    const Groups points{{3, {P(140, 61)}}};
    battle->set_pattern(9, {3}, {P(59, 61)}, obs(1, P(59, 61), points));
    battle.start(1);
    CHECK(battle.next(obs(2, P(140, 61), points), 2, actor_at()) == attack_at());
    battle.submit();
    auto failure = failed_result(2);
    msg::HidReport report;
    report.step = 2;
    report.accepted = true;
    report.pressed = true;
    failure.reports.push_back(report);
    battle.finish(failure);
    CHECK(battle.next(std::nullopt, 3) == json::array({json{{"wait", 2000}}}));
}

// (앱으로서 설명) 저장된 전투 입력 설정이 부대마다 적용되고, 대기 중인 입력을 바꾸지 않으며, 잘못된 값은 거부된다.
TEST_CASE("saved battle inputs apply to each group without replacing queued inputs and invalid values are rejected") {
    Battle battle(0, false);
    const std::map<int, msg::PointF> points{{3, P(175, 65)}, {9, P(59, 65)}, {12, P(117, 33)}};
    const Groups opening{{3, {points.at(3)}}, {9, {points.at(9)}}, {12, {points.at(12)}}};
    const auto own = P(117, 86);
    battle->set_pattern(6, {3, 9, 12}, {own}, obs(1, own, opening));

    // Python settings.save(data): 검증한 뒤에만 바꾼다(파일 쓰기는 저장 adapter 몫).
    auto save = [&](const json& data) {
        validate_battle_inputs(data);
        battle.settings.data = data;
    };
    json data = battle.settings.data;
    data["start"][1] = json{{"wait", 29}};
    for (int index = 0; index < 3; ++index) {
        data["targets"][index]["lead_px"] = 60 + index * 65;
        data["targets"][index]["pan_ms"] = 57 + index * 9;
        data["targets"][index]["attack"] = json::array({json{{"keyboard", "e"}}, json{{"wait", 2100 + index}}});
    }
    save(data);
    CHECK((*battle.start(1))[7] == json{{"wait", 29}});

    const std::vector<int> order = *battle->groups;
    for (std::size_t index = 0; index < order.size(); ++index) {
        const auto target = points.at(order[index]);
        const double frame_time = 2 + index * 5.0;
        // 한 방향키가 움직인 축만 달라지는 두 관측 프레임을 공급한다.
        const auto before = order[index] == 12 ? own : P(own.x, target.y);
        const auto move = battle.next(obs(frame_time, before, opening), frame_time);
        REQUIRE(move);
        // 시작 화살표(위 100ms)로 세로 속도를 배웠으므로 가로도 배율 비로 추정한 시간만큼 누른다(pan_ms 는 속도를 모를 때만).
        CHECK((*move)[0].contains("keydown"));
        battle.submit();
        battle->input_finished_at = frame_time + .08;
        battle.finish(ok_result());
        const auto sequence = battle.next(obs(frame_time + .15, target, opening), frame_time + .15, actor_at());
        REQUIRE(sequence);
        CHECK(battle->last_aim["applied_lead_px"].get<double>() == Approx(60 + index * 65.0).margin(.8));
        CHECK((*sequence)[3] == json{{"wait", 2100 + static_cast<int>(index)}});
        if (index == 0) {
            json changed = battle.settings.data;
            changed["targets"][0]["attack"][1] = json{{"wait", 3500}};
            save(changed);
            CHECK((*sequence)[3] == json{{"wait", 2100}});
        }
        battle.submit();
        battle.finish(ok_result());
        battle.next(std::nullopt, frame_time + 3);
    }
    json invalid = battle.settings.data;
    invalid["targets"][1]["lead_px"] = -1;
    CHECK_THROWS_AS(save(invalid), DecisionError);
    CHECK(battle.settings.data["targets"][0]["attack"][1] == json{{"wait", 3500}});
}

// (앱으로서 설명) 각 부대는 공격·복귀를 한 번씩만 하고, 모두 끝나면 퇴각을 시작한다.
TEST_CASE("each group is attacked and returned from once before the retreat starts") {
    const std::map<int, msg::PointF> points{{3, P(175, 65)}, {9, P(59, 65)}, {12, P(117, 33)}};
    for (const std::vector<int>& directions : {std::vector<int>{3, 9}, std::vector<int>{3, 9, 12}}) {
        Battle battle(0);
        Groups opening;
        for (int d : directions) opening.push_back({d, {points.at(d)}});
        battle->set_pattern(6, std::vector<int>(directions.rbegin(), directions.rend()), {P(117, 86)},
                            obs(.5, P(117, 86), opening));
        const auto startup = battle.start(1);
        REQUIRE(startup);
        validate(*startup);
        double now = 2.0;
        std::optional<json> action;
        const std::vector<int> order = *battle->groups;
        for (std::size_t index = 0; index < order.size(); ++index) {
            const int direction = order[index];
            const auto point = points.at(direction);
            const auto attack = battle.next(obs(now, point, {{direction, {point}}}), now, actor_at());
            REQUIRE(attack);
            CHECK(*attack == attack_at(960, 540, direction != order.back()));
            validate(*attack);
            CHECK(battle->index == index);
            battle.submit();
            CHECK_FALSE(battle.next(std::nullopt, now + 3));
            battle.finish(ok_result());
            now += 3.6;
            action = battle.next(std::nullopt, now);
            if (direction != order.back()) {
                CHECK_FALSE(action);
                now += .1;
            }
        }
        REQUIRE(action);
        CHECK(*action == retreat_open());
        validate(*action);
        CHECK_FALSE(battle.next(std::nullopt, now + .1));
    }
}

// (앱으로서 설명) 6초 동안 배치나 대상을 못 찾으면 전투를 빠져나간다.
TEST_CASE("battle exits after six seconds without a pattern or target") {
    for (bool has_pattern : {false, true}) {
        Battle battle(10);
        if (has_pattern) {
            battle->set_pattern(3, {9}, {P(160, 60)}, obs(10, P(110, 60)));
            battle.next(std::nullopt, 10);
            for (double now : {11.0, 13.0, 15.99}) CHECK_FALSE(battle.next(obs(now, P(110, 60)), now));
        } else {
            CHECK_FALSE(battle.next(std::nullopt, 15.99));
        }
        CHECK(battle.next(std::nullopt, 16) == retreat_open());
    }
}

// (앱으로서 설명) 감시 퇴각은 화면이 없어도 직전 입력이 성공했을 때만 다음 단계로 넘어간다.
TEST_CASE("watchdog retreat moves to the next step without frames only after a successful input") {
    Battle battle(0);
    CHECK(battle.next(std::nullopt, 6) == retreat_open());
    battle.submit();
    battle->input_finished_at = 6.1;
    battle.finish(failed_result());
    CHECK(battle.next(std::nullopt, 7.2) == retreat_open());
    battle.submit();
    battle->input_finished_at = 7.3;
    battle.finish(ok_result());
    CHECK(battle.next(std::nullopt, 8.4) == retreat_click());
    battle.submit();
    battle->input_finished_at = 8.5;
    battle.finish(ok_result());
    CHECK(battle.next(std::nullopt, 9.6) == retreat_confirm());
}

// (앱으로서 설명) 시작 탐색은 새 프레임 하나를 한 번만 쓴다(같은 프레임으로 두 번 판단하지 않게).
TEST_CASE("opening search uses each fresh frame only once") {
    Battle battle(1);
    const auto frame = obs(1.05, std::nullopt);
    CHECK_FALSE(battle.next(frame, 1.05));
    CHECK_FALSE(battle.next(frame, 1.10));
    CHECK_FALSE(battle.next(obs(1.15, std::nullopt), 1.15));
    CHECK_FALSE(battle.next(obs(1.2, P(100, 60)), 1.2));
    CHECK(battle.next(std::nullopt, 9) == retreat_open());
}

// (앱으로서 설명) 감시가 걸려도 진행 중인 이동이 끝나기를 기다렸다가 퇴각을 한 번만 시작한다.
TEST_CASE("watchdog waits for the pending movement and then exits only once") {
    Battle battle(0);
    battle.submit();
    CHECK(battle->stalled(8));
    battle->timeout_reason = "watchdog";
    CHECK_FALSE(battle.next(std::nullopt, 8));
    battle.finish(failed_result());
    CHECK(battle.next(std::nullopt, 8.1) == retreat_open());
    battle.submit();
    battle.finish(ok_result());
    CHECK_FALSE(battle.next(std::nullopt, 8.4));
}

// (앱으로서 설명) 퇴각은 메뉴 창·확인 창이 새 프레임에 보일 때까지 기다린다.
TEST_CASE("retreat waits for new menu and confirmation frames") {
    using msg::RetreatOverlay;
    Battle battle(0);
    CHECK(battle.next(std::nullopt, 8) == retreat_open());
    battle.submit();
    CHECK_FALSE(battle.next(std::nullopt, 8.25, std::nullopt, true, view(8.2, RetreatOverlay::Menu)));
    battle->input_finished_at = 8.3;
    battle.finish(ok_result());
    CHECK_FALSE(battle.next(std::nullopt, 8.6, std::nullopt, true, view(8.28, RetreatOverlay::Menu)));
    CHECK_FALSE(battle.next(std::nullopt, 8.6, std::nullopt, true, view(8.59, RetreatOverlay::NoOverlay)));
    CHECK(battle.next(std::nullopt, 8.7, std::nullopt, true, view(8.65, RetreatOverlay::Menu)) == retreat_click());
    battle.submit();
    battle->input_finished_at = 8.8;
    battle.finish(ok_result());
    CHECK_FALSE(battle.next(std::nullopt, 9, std::nullopt, true, view(8.95, RetreatOverlay::Dialog)));
    CHECK_FALSE(battle.next(std::nullopt, 9.1, std::nullopt, true, view(9.05, RetreatOverlay::Menu)));
    CHECK(battle.next(std::nullopt, 9.2, std::nullopt, true, view(9.18, RetreatOverlay::Dialog)) == retreat_confirm());
    for (const auto& sequence : {retreat_open(), retreat_click(), retreat_confirm()}) validate(sequence);
}

// (앱으로서 설명) 시스템 메뉴가 안 보이면 Esc 를 한 번 더 보내고 그래도 없으면 클릭 없이 실패로 끝낸다.
TEST_CASE("missing system menu retries escape once and then fails without clicking") {
    using msg::RetreatOverlay;
    Battle battle(0);
    CHECK(battle.next(std::nullopt, 8) == retreat_open());
    CHECK(battle.next(std::nullopt, 9.1, std::nullopt, true, view(9, RetreatOverlay::NoOverlay)) == retreat_open());
    CHECK_FALSE(battle.next(std::nullopt, 10.2, std::nullopt, true, view(10.1, RetreatOverlay::NoOverlay)));
    CHECK(battle->retreat_stage == RetreatStage::Failed);
    CHECK(battle->detail.find("시스템 메뉴 미검출") != std::string::npos);
}

// (앱으로서 설명) 확인 창이 안 보이면 메뉴가 보이는 동안에만 클릭을 다시 시도한다.
TEST_CASE("missing confirmation retries the click only while the menu is visible") {
    using msg::RetreatOverlay;
    Battle battle(0);
    battle.next(std::nullopt, 8);
    CHECK(battle.next(std::nullopt, 8.4, std::nullopt, true, view(8.3, RetreatOverlay::Menu)) == retreat_click());
    CHECK(battle.next(std::nullopt, 9.5, std::nullopt, true, view(9.49, RetreatOverlay::Menu)) == retreat_click());
    CHECK_FALSE(battle.next(std::nullopt, 10.6, std::nullopt, true, view(10.58, RetreatOverlay::Menu)));
    CHECK(battle->retreat_stage == RetreatStage::Failed);
    CHECK(battle->detail.find("확인창 미검출") != std::string::npos);
}

// (앱으로서 설명) 나중 부대가 방향 구역을 넘어가도 계속 추적하고 처음 후보를 다시 정하지 않는다.
TEST_CASE("later group is tracked across sectors without reseeding the opening candidates") {
    Battle battle(1);
    const Groups opening{{3, {P(150, 60)}}, {9, {P(82, 60), P(74, 60)}}};
    battle->set_pattern(12, {3, 9}, {P(100, 80)}, obs(1, P(100, 60), opening));
    CHECK(battle->group(9)->candidates == std::vector<msg::PointF>{P(82, 60), P(74, 60)});
    battle.start(1);
    CHECK(battle.next(obs(1.1, P(150, 60), opening), 1.1, actor_at()) == attack_at(960, 540, true));
    battle.submit();
    battle->observe(obs(2, P(150, 60), {{3, {P(150, 60)}}, {0, {P(85, 60)}}, {9, {P(76, 60)}}}));
    battle->observe(obs(3, P(150, 60), {{3, {P(150, 60)}}, {0, {P(88, 60)}}, {9, {P(80, 60)}}}));
    const auto& live = battle->group(9)->points;
    CHECK(std::set<std::pair<double, double>>{{live[0].x, live[0].y}, {live[1].x, live[1].y}} ==
          std::set<std::pair<double, double>>{{88, 60}, {80, 60}});
    battle.finish(ok_result());
    battle.next(std::nullopt, 4.11);
    const auto sequence = battle.next(obs(4.2, P(90, 60), {{0, {P(89, 60)}}, {9, {P(81, 60)}}}), 4.2, actor_at());
    CHECK(sequence == attack_at());
    CHECK(battle->last_aim["candidate_points"] == points_json({P(82, 60), P(74, 60)}));
}

// (앱으로서 설명) 화면 안에 있는 적은 시점 이동 없이 마우스 조준만으로 공격한다.
TEST_CASE("off-center enemy is attacked with mouse aim without measuring or panning") {
    Battle battle(1);
    const Groups groups{{3, {P(143, 70)}}, {9, {P(68, 61)}}};
    battle->set_pattern(9, {3}, {P(68, 61)}, obs(1, P(117, 61), groups));
    battle.start(1);
    const auto sequence = battle.next(obs(2, P(117, 61), groups), 2, actor_at(1040, 504));
    CHECK(sequence == attack_at(1560, 756));
    CHECK(battle->last_aim["desktop_target"] == json::array({1560, 756}));
    CHECK(battle->last_aim["desktop_aim"] == json::array({1560, 756}));
    CHECK(battle->movement_rates().empty());
    validate(*sequence);
}

// (앱으로서 설명) 화면 밖 적 쪽으로 시점을 옮기다가 가장자리에 체력바가 보이면 멈춘다.
TEST_CASE("camera pans toward an off-screen enemy and stops when its bar appears at the edge") {
    Battle battle(1);
    const Groups groups{{3, {P(153, 61)}}, {9, {P(70, 61)}}};
    battle->set_pattern(9, {3}, {P(70, 61)}, obs(1, P(117, 61), groups));
    battle.start(1);
    CHECK(battle.next(obs(2, P(117, 61), groups), 2) == pulse("right"));
    battle.submit();
    CHECK_FALSE(battle.next(obs(2.05, P(123, 61), groups), 2.05, actor_at(1104, 360)));
    battle->input_finished_at = 2.06;
    battle.finish(ok_result());
    CHECK(battle.next(obs(2.12, P(123, 61), groups), 2.12, actor_at(1104, 360)) == attack_at(1656, 540));
}

// (앱으로서 설명) 추정 위치는 화면 안인데 체력바로 확인되지 않으면 움직이지 않고 기다린다.
TEST_CASE("camera holds when the estimated target is in view but not confirmed") {
    Battle battle(1);
    const Groups groups{{3, {P(132, 61)}}, {9, {P(68, 61)}}};
    battle->set_pattern(9, {3}, {P(68, 61)}, obs(1, P(117, 61), groups));
    battle.start(1);
    CHECK_FALSE(battle.next(obs(2, P(117, 61), groups), 2));
    msg::BattleScene covered;
    covered.center_overlay = true;
    CHECK_FALSE(battle.next(obs(2.1, P(117, 61), groups), 2.1, covered));
    CHECK_FALSE(battle->attack_pending);
}

// (앱으로서 설명) 처음 구역을 벗어난 부대도 체력바로 조준한다.
TEST_CASE("health bar aims at a group that left its opening sector") {
    Battle battle(1);
    const Groups original{{9, {P(85, 61)}}, {3, {P(154, 61)}}};
    battle->set_pattern(3, {9}, {P(154, 61)}, obs(1, P(90, 61), original));
    battle.start(1);
    const Groups updated{{0, {P(96, 61)}}, {3, {P(154, 61)}}};
    CHECK(battle.next(obs(2, P(96, 61), updated), 2, actor_at()) == attack_at());
    CHECK(battle->target == P(96, 61));
    CHECK(battle->last_aim["live_group_points"] == points_json({P(96, 61)}));
}

// (앱으로서 설명) 공격에는 새 프레임·적 체력바·마우스 연결이 모두 필요하다.
TEST_CASE("centered bar attack needs a fresh frame, an enemy bar and a mouse") {
    Battle battle(1);
    const Groups opening{{3, {P(140, 61)}}, {9, {P(134, 61)}}};
    battle->set_pattern(9, {3}, {P(134, 61)}, obs(1, P(134, 61), opening));
    battle.start(1);
    CHECK_FALSE(battle.next(obs(2, P(134, 61), opening), 2, actor_at()));
    CHECK_FALSE(battle.next(obs(2.24, P(140, 61), opening), 2.46, actor_at()));
    CHECK_FALSE(battle.next(obs(2.50, P(140, 61), opening), 2.50, actor_at(), false));
    CHECK(battle.next(obs(2.60, P(140, 61), opening), 2.60, actor_at()) == attack_at());
}

// (앱으로서 설명) 이전 부대의 공격·복귀가 끝난 뒤에만 다음 부대를 계획한다.
TEST_CASE("next group is planned only after the previous attack and return finish") {
    Battle battle(1);
    const Groups points{{3, {P(150, 60)}}, {9, {P(60, 60)}}};
    battle->set_pattern(12, {3, 9}, {P(100, 84)}, obs(1, P(100, 84), points));
    battle.start(1);
    CHECK(battle.next(obs(2, P(150, 60), points), 2, actor_at()) == attack_at(960, 540, true));
    battle.submit();
    // 여기서는 이동 계획의 흔적(측정 대기·화살표)이 없는지로 본다.
    CHECK_FALSE(battle.next(obs(2.2, P(150, 60), points), 2.2));
    battle->input_finished_at = 5.2;
    battle.finish(ok_result());
    CHECK_FALSE(battle.next(obs(5.1, P(150, 60), points), 5.21));
    CHECK_FALSE(battle->pending_movement);
    CHECK_FALSE(battle->last_aim.contains("arrow"));
    const auto next_batch = battle.next(obs(5.3, P(100, 84), points), 5.31);
    REQUIRE(next_batch);
    CHECK(((*next_batch)[0] == json{{"keydown", "left"}} || (*next_batch)[0] == json{{"keydown", "up"}}));
    CHECK(battle->last_aim["direction"] == 9);
    CHECK(battle->last_aim["center"] == point_json(P(100, 84)));
}

// (앱으로서 설명) 미니맵 점이 잠시 사라져도 마지막 부대 안내를 유지해 시점 탐색을 이어 간다.
TEST_CASE("missing dots keep the last group guide for the camera search") {
    Battle battle(1);
    const Groups opening{{12, {P(120, 32)}}, {9, {P(70, 60), P(64, 63)}}};
    battle->set_pattern(12, {9}, {P(120, 32)}, obs(1, P(117, 61), opening));
    battle.start(1);
    CHECK(battle.next(obs(2, P(117, 61), {{12, {P(120, 32)}}}), 2) == pulse("left"));
    CHECK(battle->last_aim["minimap_guide"] == point_json(P(67, 61.5)));
    CHECK(battle->last_aim["live_group_points"] == json::array());
    CHECK_FALSE(battle->attack_pending);
}

// (앱으로서 설명) 후보 안내는 부대 전체 점을, 내 중심은 내 점들을 쓴다.
TEST_CASE("candidate guide uses the whole group and my center uses my dots") {
    Battle battle(0);
    const std::vector<msg::PointF> own{P(110, 90), P(130, 90)};
    const std::vector<msg::PointF> enemy{P(82, 66), P(84, 63), P(70, 66)};
    battle->set_pattern(6, {9}, own, obs(1, P(120, 88), {{6, own}, {9, enemy}}));
    CHECK(battle->own_center == P(120, 90));
    CHECK(battle->group(9)->candidates == enemy);
    CHECK(battle->group(9)->guide == P(236.0 / 3, 65));
    CHECK_FALSE(battle->target);
}

// (앱으로서 설명) 보이는 몬스터들의 평균 위치로 한 번 조준한다.
TEST_CASE("camera aims once at the average of the visible monsters") {
    Battle battle(0);
    const auto camera = P(117, 61);
    const std::vector<msg::PointF> own{P(80, 61)};
    const Groups opening{{9, own}, {3, {P(126, 61), P(134, 63)}}};
    battle->set_pattern(9, {3}, own, obs(1, camera, opening));
    battle.start(1);
    msg::BattleScene scene = actor_at(780, 360);
    scene.bars.push_back(actor_at(900, 392).bars[0]);
    CHECK(battle.next(obs(2, camera, opening), 2, scene) == attack_at(1260, 564));
    CHECK(battle->last_aim["aim_segment"][1] == point_json(P(840, 376)));
    CHECK(battle->last_aim["matched_health_bars"].size() == 2);
}

TEST_CASE("battle inputs upgrade and both edited opening stages run in order") {
    Battle battle(1);
    auto saved = battle.settings.data;
    saved.erase("opening");
    saved.erase("hp_offset_px");
    saved["start"] = json::array({json{{"keyboard", "2"}}});
    auto upgraded = upgrade_battle_inputs(saved);
    CHECK(upgraded.at("hp_offset_px") == 100);
    CHECK(upgraded.at("start") == saved.at("start"));
    upgraded["opening"]["3"] = json::array({json{{"keyboard", "w"}}});
    validate_battle_inputs(upgraded);
    battle.settings.data = upgraded;
    battle->set_pattern(3, {6}, {P(175,61)}, obs(1, P(175,61)));
    CHECK(battle.next(std::nullopt, 1) == join_steps(upgraded["opening"]["3"], saved["start"]));
}
TEST_CASE("a single visible flank can trigger an attack on a spread group") {
    Battle battle(1);
    const auto camera = P(117,61);
    const Groups groups{{3,{P(120,61),P(138,61)}},{9,{P(65,61)}}};
    battle->set_pattern(9, {3}, {P(65,61)}, obs(1,camera,groups));
    REQUIRE(battle.start(1));
    CHECK(battle.next(obs(2,camera,groups),2,actor_at(686,360)) == attack_at(1029,540));
}

TEST_CASE("aim uses the monster center from the health bar reading as is") {
    // 몬스터 중심 y(HP바 아래 거리)는 판독 단계가 설정값으로 정한다. 판단은 받은 중심을 그대로 조준한다.
    Battle battle(1);
    const auto center = P(117,61);
    const Groups groups{{9,{P(70,61)}},{3,{center}}};
    battle->set_pattern(9, {3}, {P(70,61)}, obs(1,center,groups));
    REQUIRE(battle.start(1));
    auto scene = actor_at();
    scene.bars.front().anchor = P(640, 300 + 70);
    CHECK(battle.next(obs(2,center,groups),2,scene) == attack_at(960, 555));
}

// (앱으로서 설명) 조준을 당기는 기준(아군)은 시작 때 아군 위치를 맵 정중앙 쪽으로 설정 거리만큼 옮긴 점이다.
TEST_CASE("lead pulls toward my opening position moved toward the map center") {
    for (const auto& [shift, expected_x] : std::vector<std::pair<int, int>>{{0, 1360}, {20, 1360}, {200, 1160}}) {
        Battle battle(1, false);
        battle.settings.data["ally_center_px"] = shift;
        for (auto& target : battle.settings.data["targets"]) target["lead_px"] = 100;
        // 아군은 3시(175,61)에서 시작했고, 대상은 지금 화면 중앙 오른쪽에 보인다.
        const auto camera = P(117, 61);
        const Groups groups{{3, {P(175, 61)}}, {9, {P(130, 61)}}};
        battle->set_pattern(3, {9}, {P(175, 61)}, obs(1, camera, groups));
        REQUIRE(battle.start(1));
        // 몬스터 중심은 프레임 (840,360) = 데스크톱 (1260,540). 아군 기준점이 오른쪽에 있으면 오른쪽으로 100px 당긴다.
        // 200px 보정은 맵 중앙(117,61 = 화면 640)에서 멈추므로 기준점이 몬스터 왼쪽이 되어 왼쪽으로 당긴다.
        const auto sequence = battle.next(obs(2, camera, groups), 2, actor_at(840, 360));
        REQUIRE(sequence);
        CHECK((*sequence)[0] == json{{"goto", {{"x", expected_x}, {"y", 540}}}});
        INFO("shift " << shift);
        CHECK(battle->last_aim["own_reference"][0].get<double>() == Approx(std::max(117.0, 175.0 - shift)));
    }
}
