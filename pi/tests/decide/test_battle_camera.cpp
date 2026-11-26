// BattleCamera 시나리오 테스트(legacy/tests/test_battle_camera.py BattleCameraTests 를 옮긴 것).
// 관측·장면을 직접 넣고, 입력 결과는 input_submitted·deliver 로 흉내 낸다(Python Future.set_result).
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
struct Battle {
    BattleInputs settings;
    std::unique_ptr<BattleCamera> plan;
    std::int64_t next_id = 0;

    explicit Battle(double now, bool zero_lead = true) {
        if (zero_lead)
            for (auto& target : settings.data["targets"]) target["lead_px"] = 0;
        plan = std::make_unique<BattleCamera>(BattleKey{1, 1, 1}, now, settings);
    }
    BattleCamera* operator->() { return plan.get(); }
    std::int64_t submit() {
        plan->input_submitted(++next_id);
        return next_id;
    }
    void finish(const msg::SequenceResult& result) { REQUIRE(plan->deliver(next_id, result)); }
    std::optional<json> next(std::optional<Observation> observation, double now,
                             std::optional<msg::BattleScene> scene = std::nullopt, bool mouse_ready = true,
                             std::optional<RetreatView> retreat = std::nullopt) {
        return plan->next_sequence(observation, now, mouse_ready, true, retreat, scene);
    }
};

json pulse(const char* arrow, long long hold = 50) { return arrow_pulse(arrow, hold); }

RetreatView view(double stamp, msg::RetreatOverlay overlay) { return RetreatView{stamp, overlay}; }

using Groups = std::vector<std::pair<int, std::vector<msg::PointF>>>;

void validate(const json& steps) { common::validate_sequence(steps, 1920, 1080); }

}  // namespace

TEST_CASE("plan_approach presses an arrow only to bring the projected target into view") {
    struct Case {
        msg::PointF center, target;
        const char* expected;
    };
    for (const Case& c : {Case{P(176, 61), P(117, 86), "left"}, Case{P(117, 86), P(117, 61), "up"},
                          Case{P(117, 31), P(117, 61), "down"}}) {
        const auto move = plan_approach(project_target(c.center, c.target), {}, {}, 50);
        REQUIRE(move);
        CHECK(*move == ApproachMove{c.expected, 50, std::nullopt});
    }
    CHECK_FALSE(plan_approach(P(840, 420), {}, {}, 50));
}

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
        CHECK(non_wait(*sequence) == json::array({json{{"keyboard", "q"}}, json{{"keyboard", "6"}},
                                                  json{{"goto", {{"x", xy.first}, {"y", xy.second}}}},
                                                  json{{"click", 1}}}));
    }
}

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

TEST_CASE("camera uses fresh feedback frames and relearns a different map scale") {
    for (double displacement : {4.0, 8.0}) {
        Battle battle(1);
        const auto center = P(117, 80);
        const Groups points{{12, {P(117, 80 - displacement - 10)}}};
        battle->set_pattern(6, {12}, {center}, obs(1, center, points));
        battle.next(std::nullopt, 1);
        CHECK(battle.next(obs(2, center, points), 2) == pulse("up"));
        CHECK(battle->movement_rates().empty());
        battle.submit();
        const auto after = P(117, 80 - displacement);
        CHECK_FALSE(battle.next(obs(2.05, after, points), 2.05));
        battle->input_finished_at = 2.11;
        battle.finish(ok_result());
        CHECK_FALSE(battle.next(obs(2.12, after, points), 2.12));
        CHECK(battle.next(obs(2.2, after, points), 2.2) == pulse("up"));
        CHECK(battle->last_feedback["sample_px_per_ms"].get<double>() == displacement / 50);
        CHECK(battle->last_feedback["sample_px_per_press"].get<double>() == displacement);
        battle.submit();
        battle->input_finished_at = 2.41;
        battle.finish(ok_result());
        const auto centered = P(117, after.y - displacement);
        CHECK(battle.next(obs(2.5, centered, points), 2.5, actor_at()) == attack_at());
    }
}

TEST_CASE("feedback frame updates the group but keeps the opening own center") {
    Battle battle(1);
    const auto before = P(117, 80);
    const Groups opening{{6, {before}}, {12, {P(117, 61)}}};
    battle->set_pattern(6, {12}, {before}, obs(1, before, opening));
    battle.next(std::nullopt, 1);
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

TEST_CASE("no camera movement switches to another axis and does not learn a zero rate") {
    Battle battle(1);
    const auto center = P(175, 61), target = P(117, 85);
    const Groups points{{6, {target}}};
    battle->set_pattern(3, {6}, {center}, obs(1, center, points));
    battle.next(std::nullopt, 1);
    CHECK(battle.next(obs(2, center, points), 2) == pulse("left"));
    battle.submit();
    battle->input_finished_at = 2.11;
    battle.finish(ok_result());
    CHECK_FALSE(battle.next(obs(2.2, center, points), 2.2));
    CHECK(battle.next(obs(2.4, center, points), 2.4) == pulse("down"));
    CHECK(battle->movement_rates().empty());
    CHECK(battle->last_feedback["sample_px_per_ms"].is_null());
}

TEST_CASE("attack retry keeps the remaining wait and does not resend e") {
    const json returning = json::array({json{{"keyboard", "3"}}, json{{"wait", 50}}, json{{"keyboard", "3"}}});
    for (int completed : {3, 4}) {
        json expected = returning;
        if (completed == 3) expected.insert(expected.begin(), json{{"wait", 2000}});
        Battle battle(1);
        const Groups points{{3, {P(140, 61)}}, {12, {P(117, 30)}}};
        battle->set_pattern(6, {3, 12}, {P(60, 61)}, obs(1, P(60, 61), points));
        battle.next(std::nullopt, 1);
        CHECK(battle.next(obs(2, P(140, 61), points), 2, actor_at()) == attack_at(960, 540, true));
        battle.submit();
        battle.finish(failed_result(completed));
        CHECK(battle.next(std::nullopt, 3) == expected);
        CHECK(battle->index == 0);
    }
}

TEST_CASE("attack retry does not repeat a press accepted before the keyup failed") {
    Battle battle(0);
    const Groups points{{3, {P(140, 61)}}};
    battle->set_pattern(9, {3}, {P(59, 61)}, obs(1, P(59, 61), points));
    battle.next(std::nullopt, 1);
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
    CHECK((*battle.next(std::nullopt, 1))[1] == json{{"wait", 29}});

    const std::vector<int> order = *battle->groups;
    for (std::size_t index = 0; index < order.size(); ++index) {
        const auto target = points.at(order[index]);
        const double frame_time = 2 + index * 5.0;
        const auto move = battle.next(obs(frame_time, own, opening), frame_time);
        REQUIRE(move);
        CHECK((*move)[1] == json{{"wait", data["targets"][index]["pan_ms"]}});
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

TEST_CASE("each group is attacked and returned from once before the retreat starts") {
    const std::map<int, msg::PointF> points{{3, P(175, 65)}, {9, P(59, 65)}, {12, P(117, 33)}};
    for (const std::vector<int>& directions : {std::vector<int>{3, 9}, std::vector<int>{3, 9, 12}}) {
        Battle battle(0);
        Groups opening;
        for (int d : directions) opening.push_back({d, {points.at(d)}});
        battle->set_pattern(6, std::vector<int>(directions.rbegin(), directions.rend()), {P(117, 86)},
                            obs(.5, P(117, 86), opening));
        const auto startup = battle.next(std::nullopt, 1);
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

TEST_CASE("opening search uses each fresh frame only once") {
    Battle battle(1);
    const auto frame = obs(1.05, std::nullopt);
    CHECK((*battle.next(frame, 1.05))[0] == json{{"keydown", "left"}});
    CHECK_FALSE(battle.next(frame, 1.10));
    CHECK((*battle.next(obs(1.15, std::nullopt), 1.15))[0] == json{{"keydown", "right"}});
    CHECK_FALSE(battle.next(obs(1.2, P(100, 60)), 1.2));
    CHECK(battle.next(std::nullopt, 9) == retreat_open());
}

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

TEST_CASE("missing system menu retries escape once and then fails without clicking") {
    using msg::RetreatOverlay;
    Battle battle(0);
    CHECK(battle.next(std::nullopt, 8) == retreat_open());
    CHECK(battle.next(std::nullopt, 9.1, std::nullopt, true, view(9, RetreatOverlay::NoOverlay)) == retreat_open());
    CHECK_FALSE(battle.next(std::nullopt, 10.2, std::nullopt, true, view(10.1, RetreatOverlay::NoOverlay)));
    CHECK(battle->retreat_stage == RetreatStage::Failed);
    CHECK(battle->detail.find("시스템 메뉴 미검출") != std::string::npos);
}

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

TEST_CASE("later group is tracked across sectors without reseeding the opening candidates") {
    Battle battle(1);
    const Groups opening{{3, {P(150, 60)}}, {9, {P(82, 60), P(74, 60)}}};
    battle->set_pattern(12, {3, 9}, {P(100, 80)}, obs(1, P(100, 60), opening));
    CHECK(battle->group(9)->candidates == std::vector<msg::PointF>{P(82, 60), P(74, 60)});
    battle.next(std::nullopt, 1);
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

TEST_CASE("off-center enemy is attacked with mouse aim without measuring or panning") {
    Battle battle(1);
    const Groups groups{{3, {P(143, 70)}}, {9, {P(68, 61)}}};
    battle->set_pattern(9, {3}, {P(68, 61)}, obs(1, P(117, 61), groups));
    battle.next(std::nullopt, 1);
    const auto sequence = battle.next(obs(2, P(117, 61), groups), 2, actor_at(1040, 504));
    CHECK(sequence == attack_at(1560, 756));
    CHECK(battle->last_aim["desktop_target"] == json::array({1560, 756}));
    CHECK(battle->last_aim["desktop_aim"] == json::array({1560, 756}));
    CHECK(battle->movement_rates().empty());
    validate(*sequence);
}

TEST_CASE("camera pans toward an off-screen enemy and stops when its bar appears at the edge") {
    Battle battle(1);
    const Groups groups{{3, {P(153, 61)}}, {9, {P(70, 61)}}};
    battle->set_pattern(9, {3}, {P(70, 61)}, obs(1, P(117, 61), groups));
    battle.next(std::nullopt, 1);
    CHECK(battle.next(obs(2, P(117, 61), groups), 2) == pulse("right"));
    battle.submit();
    CHECK_FALSE(battle.next(obs(2.05, P(123, 61), groups), 2.05, actor_at(1104, 360)));
    battle->input_finished_at = 2.06;
    battle.finish(ok_result());
    CHECK(battle.next(obs(2.12, P(123, 61), groups), 2.12, actor_at(1104, 360)) == attack_at(1656, 540));
}

TEST_CASE("camera holds when the estimated target is in view but not confirmed") {
    Battle battle(1);
    const Groups groups{{3, {P(132, 61)}}, {9, {P(68, 61)}}};
    battle->set_pattern(9, {3}, {P(68, 61)}, obs(1, P(117, 61), groups));
    battle.next(std::nullopt, 1);
    CHECK_FALSE(battle.next(obs(2, P(117, 61), groups), 2));
    msg::BattleScene covered;
    covered.center_overlay = true;
    CHECK_FALSE(battle.next(obs(2.1, P(117, 61), groups), 2.1, covered));
    CHECK_FALSE(battle->attack_pending);
}

TEST_CASE("health bar aims at a group that left its opening sector") {
    Battle battle(1);
    const Groups original{{9, {P(85, 61)}}, {3, {P(154, 61)}}};
    battle->set_pattern(3, {9}, {P(154, 61)}, obs(1, P(90, 61), original));
    battle.next(std::nullopt, 1);
    const Groups updated{{0, {P(96, 61)}}, {3, {P(154, 61)}}};
    CHECK(battle.next(obs(2, P(96, 61), updated), 2, actor_at()) == attack_at());
    CHECK(battle->target == P(96, 61));
    CHECK(battle->last_aim["live_group_points"] == points_json({P(96, 61)}));
}

TEST_CASE("centered bar attack needs a fresh frame, an enemy bar and a mouse") {
    Battle battle(1);
    const Groups opening{{3, {P(140, 61)}}, {9, {P(134, 61)}}};
    battle->set_pattern(9, {3}, {P(134, 61)}, obs(1, P(134, 61), opening));
    battle.next(std::nullopt, 1);
    CHECK_FALSE(battle.next(obs(2, P(134, 61), opening), 2, actor_at()));
    CHECK_FALSE(battle.next(obs(2.24, P(140, 61), opening), 2.46, actor_at()));
    CHECK_FALSE(battle.next(obs(2.50, P(140, 61), opening), 2.50, actor_at(), false));
    CHECK(battle.next(obs(2.60, P(140, 61), opening), 2.60, actor_at()) == attack_at());
}

TEST_CASE("next group is planned only after the previous attack and return finish") {
    Battle battle(1);
    const Groups points{{3, {P(150, 60)}}, {9, {P(60, 60)}}};
    battle->set_pattern(12, {3, 9}, {P(100, 84)}, obs(1, P(100, 84), points));
    battle.next(std::nullopt, 1);
    CHECK(battle.next(obs(2, P(150, 60), points), 2, actor_at()) == attack_at(960, 540, true));
    battle.submit();
    // Python 은 plan_approach 를 막아 두고 확인했다. 여기서는 이동 계획의 흔적(측정 대기·화살표)이 없는지로 본다.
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

TEST_CASE("missing dots keep the last group guide for the camera search") {
    Battle battle(1);
    const Groups opening{{12, {P(120, 32)}}, {9, {P(70, 60), P(64, 63)}}};
    battle->set_pattern(12, {9}, {P(120, 32)}, obs(1, P(117, 61), opening));
    battle.next(std::nullopt, 1);
    CHECK(battle.next(obs(2, P(117, 61), {{12, {P(120, 32)}}}), 2) == pulse("left"));
    CHECK(battle->last_aim["minimap_guide"] == point_json(P(67, 61.5)));
    CHECK(battle->last_aim["live_group_points"] == json::array());
    CHECK_FALSE(battle->attack_pending);
}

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

TEST_CASE("camera aims once at the average of the visible monsters") {
    Battle battle(0);
    const auto camera = P(117, 61);
    const std::vector<msg::PointF> own{P(80, 61)};
    const Groups opening{{9, own}, {3, {P(126, 61), P(134, 63)}}};
    battle->set_pattern(9, {3}, own, obs(1, camera, opening));
    battle.next(std::nullopt, 1);
    msg::BattleScene scene = actor_at(780, 360);
    scene.bars.push_back(actor_at(900, 392).bars[0]);
    CHECK(battle.next(obs(2, camera, opening), 2, scene) == attack_at(1260, 564));
    CHECK(battle->last_aim["aim_segment"][1] == point_json(P(840, 376)));
    CHECK(battle->last_aim["matched_health_bars"].size() == 2);
}
