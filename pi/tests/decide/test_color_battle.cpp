// 색상 식별 모드 판단 테스트: 시야 중심 추정(CameraTracker), 색 묶음 연관·조준 계산(color_aim), 이동 시간 표(CameraProfiles),
// 그리고 BattleCamera 의 색상 모드 시나리오(흰 사각형·이동량만으로 조준, 표로 첫 이동, 추가 이동 상한).
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <memory>

#include "common/battle_color.hpp"
#include "common/sequence.hpp"
#include "decide/battle_camera.hpp"
#include "decide/battle_inputs.hpp"
#include "decide/camera_profile.hpp"
#include "decide/camera_tracker.hpp"
#include "decide/color_aim.hpp"
#include "decide/errors.hpp"
#include "decide/video_policy.hpp"
#include "helpers.hpp"

using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;
using Catch::Approx;

namespace {

msg::CameraMotion motion_at(double x, double y, std::uint64_t epoch = 0) {
    msg::CameraMotion motion;
    motion.offset = {x, y};
    motion.epoch = epoch;
    motion.measured = true;
    motion.current = true;
    return motion;
}

msg::CameraMotion skipped_motion(double x, double y, std::uint64_t epoch = 0) {
    msg::CameraMotion motion = motion_at(x, y, epoch);
    motion.measured = false;
    motion.current = false;
    return motion;
}

msg::ColorScene scene_with(std::initializer_list<msg::PointF> centers) {
    msg::ColorScene scene;
    for (const auto& center : centers) {
        msg::ColorCluster cluster;
        cluster.center = center;
        cluster.centroid = center;
        cluster.x = static_cast<int>(center.x) - 30;
        cluster.y = static_cast<int>(center.y) - 30;
        cluster.w = cluster.h = 60;
        cluster.pixels = 2000;
        scene.clusters.push_back(cluster);
        scene.pixels += cluster.pixels;
    }
    return scene;
}

// ColorBattle 은 색상 식별 모드 설정과 이동 시간 표, 그 설정으로 만든 계획을 함께 들고 있다.
struct ColorBattle {
    BattleInputs settings;
    CameraProfiles profiles;
    std::unique_ptr<BattleCamera> plan;
    std::int64_t next_id = 0;

    explicit ColorBattle(double now) {
        settings.data["battle_mode"] = common::kBattleModeColor;
        plan = std::make_unique<BattleCamera>(BattleKey{1, 1, 1}, now, settings, std::nullopt, &profiles);
    }
    BattleCamera* operator->() { return plan.get(); }
    // 내 방향 6시, 상대 9·3시. 9시 부대(첫 대상)는 target, 아군은 (117, 86).
    void lock(msg::PointF target, msg::PointF home = P(117, 61)) {
        plan->set_pattern(6, {9, 3}, {P(117, 86)}, obs(1, home, {{6, {P(117, 86)}}, {9, {target}}, {3, {P(176, 61)}}}));
    }
    std::optional<json> start(double now) { return plan->next_sequence(std::nullopt, now); }
    std::optional<json> next(const Observation& observation, double now, const std::optional<msg::ColorScene>& color) {
        return plan->next_sequence(observation, now, true, true, std::nullopt, std::nullopt, color);
    }
    void complete(double finished_at) {
        plan->input_submitted(++next_id);
        plan->input_finished_at = finished_at;
        REQUIRE(plan->deliver(next_id, ok_result()));
    }
};

Observation color_obs(double stamp, std::optional<msg::PointF> center, std::optional<msg::CameraMotion> motion,
                      std::optional<msg::PointF> border = std::nullopt) {
    Observation observation = obs(stamp, center, {{6, {P(117, 86)}}});
    observation.motion = motion;
    observation.border_center = border;
    return observation;
}

msg::PointI first_goto(const json& sequence) {
    for (const auto& step : sequence)
        if (step.is_object() && step.contains("goto") && step["goto"].is_object())
            return {step["goto"]["x"].get<int>(), step["goto"]["y"].get<int>()};
    FAIL("no goto step");
    return {};
}

}  // namespace

TEST_CASE("camera tracker prefers the white box and re-anchors the motion sum on it") {
    CameraTracker tracker;
    auto fix = tracker.update(1, P(100, 50), std::nullopt, motion_at(0, 0), kScale);
    REQUIRE(fix);
    CHECK(fix->source == CameraSource::WhiteBox);
    // 흰 사각형이 사라지면 확인 위치 + 이동량(frame px ÷ 배율)으로 이어 간다.
    fix = tracker.update(2, std::nullopt, std::nullopt, motion_at(155, -32), kScale);
    REQUIRE(fix);
    CHECK(fix->source == CameraSource::Motion);
    CHECK(fix->center.x == Approx(110));
    CHECK(fix->center.y == Approx(48));
    // 흰 사각형이 다시 보이면 그 위치가 새 기준이다(이동량 오차가 쌓이지 않는다).
    tracker.update(3, P(112, 48), std::nullopt, motion_at(155, -32), kScale);
    fix = tracker.update(4, std::nullopt, std::nullopt, motion_at(155 + 31, -32), kScale);
    REQUIRE(fix);
    CHECK(fix->center.x == Approx(114));
}

TEST_CASE("camera tracker uses a border match only when it agrees with the motion prediction") {
    CameraTracker tracker;
    tracker.update(1, P(100, 50), std::nullopt, motion_at(0, 0), kScale);
    auto fix = tracker.update(2, std::nullopt, P(140, 50), motion_at(0, 0), kScale);
    REQUIRE(fix);
    CHECK(fix->source == CameraSource::Motion);  // 40px 어긋난 테두리 후보는 버린다
    fix = tracker.update(3, std::nullopt, P(102, 51), motion_at(0, 0), kScale);
    REQUIRE(fix);
    CHECK(fix->source == CameraSource::Border);
    CHECK(fix->center == P(102, 51));
}

TEST_CASE("camera tracker bridges a broken motion sum with the sent arrow moves") {
    CameraTracker tracker;
    tracker.update(1, P(100, 50), std::nullopt, motion_at(0, 0, 3), kScale);
    // 오른쪽 화살표로 미니맵 5px 옮겼는데 그동안 이동량을 못 재 새 epoch 로 다시 시작했다.
    tracker.add_command(P(5, 0));
    auto fix = tracker.update(2, std::nullopt, std::nullopt, motion_at(0, 0, 4), kScale);
    REQUIRE(fix);
    CHECK(fix->source == CameraSource::DeadReckoning);
    CHECK(fix->center == P(105, 50));
    // 새 epoch 의 누적과 함께 기준을 다시 잡았으므로 이후는 이동량으로 이어 간다.
    fix = tracker.update(3, std::nullopt, std::nullopt, motion_at(31, 0, 4), kScale);
    REQUIRE(fix);
    CHECK(fix->source == CameraSource::Motion);
    CHECK(fix->center.x == Approx(107));
}

TEST_CASE("camera tracker keeps the last measured anchor across skipped motion frames") {
    CameraTracker tracker;
    tracker.update(1, P(100, 50), std::nullopt, motion_at(0, 0), kScale);
    tracker.add_command(P(3, 0));
    // 이펙트로 한 장을 못 쟀다: 누적은 마지막으로 잰 값이라 방향키 추정으로 본다.
    auto fix = tracker.update(2, std::nullopt, std::nullopt, skipped_motion(0, 0), kScale);
    REQUIRE(fix);
    CHECK(fix->source == CameraSource::DeadReckoning);
    CHECK(fix->center == P(103, 50));
    // 다음 장은 마지막으로 잰 프레임과 비교한 누적이라 건너뛴 구간의 이동까지 들어 있다.
    fix = tracker.update(3, std::nullopt, std::nullopt, motion_at(62, 0), kScale);
    REQUIRE(fix);
    CHECK(fix->source == CameraSource::Motion);
    CHECK(fix->center.x == Approx(104));
}

TEST_CASE("camera tracker stops guessing after a move it cannot measure") {
    CameraTracker tracker;
    tracker.update(1, P(100, 50), std::nullopt, std::nullopt, kScale);
    // 흰 사각형만 있고 이동량이 없을 때는 방향키 추정으로 이어 간다.
    tracker.add_command(P(0, -4));
    auto fix = tracker.update(2, std::nullopt, std::nullopt, std::nullopt, kScale);
    REQUIRE(fix);
    CHECK(fix->center == P(100, 46));
    // 시점 복귀(3→3)처럼 이동량을 모르는 입력 뒤에는 다시 확인할 때까지 위치를 정하지 않는다.
    tracker.mark_unknown();
    CHECK_FALSE(tracker.update(3, std::nullopt, std::nullopt, std::nullopt, kScale));
    fix = tracker.update(4, std::nullopt, P(80, 40), std::nullopt, kScale);
    REQUIRE(fix);
    CHECK(fix->source == CameraSource::Border);
    // 같은 시각 이하의 프레임은 다시 계산하지 않는다.
    CHECK(tracker.update(4, P(1, 1), std::nullopt, std::nullopt, kScale)->center == P(80, 40));
}

TEST_CASE("robust center ignores the one ally that walked away") {
    const auto center = robust_center({P(110, 85), P(112, 86), P(111, 87), P(113, 85), P(112, 84), P(130, 70)});
    CHECK(center.x == Approx(111.6));
    CHECK(center.y == Approx(85.4));
    CHECK(robust_center({P(5, 5)}) == P(5, 5));
}

TEST_CASE("visible color group falls back to the nearest clear cluster within the relaxed radius") {
    const msg::PointF camera = P(117, 61);
    // 화면 (454, 360) → 미니맵 (105, 61). 대상 점 (90, 61) 과 15px 떨어져 엄격한 반경(10)에는 못 든다.
    const auto scene = scene_with({P(454, 360)});
    CHECK_FALSE(visible_color_group(scene, camera, {P(90, 61)}, {P(150, 61)}, kScale, 10));
    const auto relaxed = visible_color_group(scene, camera, {P(90, 61)}, {P(150, 61)}, kScale, 10, 20);
    REQUIRE(relaxed);
    CHECK(relaxed->relaxed);
    // 다른 부대 점이 더 가까우면 완화 반경에서도 고르지 않는다.
    CHECK_FALSE(visible_color_group(scene, camera, {P(90, 61)}, {P(110, 61)}, kScale, 10, 20));
}

TEST_CASE("color aim lands on the line between monster and ally at the lead distance") {
    // new_battel_logic.md §13 의 예: M=(600,300), A=(1200,750), L=200 → P=(760,420).
    ColorAimInput input;
    input.monster_frame = P(400, 200);
    input.ally_frame = P(800, 500);
    input.map_center_frame = P(640, 360);
    input.lead = 200;
    const ColorAim aim = solve_color_aim(input);
    CHECK(aim.aim == msg::PointI{760, 420});
    CHECK(aim.distance == Approx(750));
    CHECK(aim.applied_lead == Approx(200));
    CHECK(aim.line_error < 1e-9);
    CHECK(aim.toward_ally);
}

TEST_CASE("color aim applies the skin offset before drawing the aim line") {
    ColorAimInput input;
    input.monster_frame = P(400, 200);
    input.ally_frame = P(400, 600);
    input.map_center_frame = P(640, 360);
    input.skin_dy = 80;
    input.lead = 100;
    const ColorAim aim = solve_color_aim(input);
    CHECK(aim.monster == P(600, 380));
    // 아군이 바로 아래라 조준점은 보정한 몬스터 기준점에서 아래로 100px.
    CHECK(aim.aim == msg::PointI{600, 480});
}

TEST_CASE("color aim keeps the line slope when the ally is off screen") {
    ColorAimInput input;
    input.monster_frame = P(500, 300);
    input.ally_frame = P(1500, 900);  // 노트북 (2250, 1350): 화면 밖
    input.map_center_frame = P(640, 360);
    input.lead = 200;
    const ColorAim aim = solve_color_aim(input);
    CHECK(aim.ally_raw == P(2250, 1350));
    CHECK(aim.applied_lead == Approx(200).margin(1));
    CHECK(aim.line_error < 1);
    CHECK(aim.toward_ally);
}

TEST_CASE("color aim moves the ally reference toward the map center in desktop px") {
    ColorAimInput input;
    input.monster_frame = P(400, 200);
    input.ally_frame = P(640, 560);       // 노트북 (960, 840)
    input.map_center_frame = P(640, 360); // 노트북 (960, 540)
    input.ally_offset = 100;
    const ColorAim aim = solve_color_aim(input);
    CHECK(aim.ally == P(960, 740));
}

TEST_CASE("visible color group picks the cluster near the target squad and skips other squads") {
    const msg::PointF camera = P(117, 61);
    // 화면 (454, 360) → 미니맵 (105, 61), 화면 (826, 360) → 미니맵 (129, 61).
    const auto scene = scene_with({P(454, 360), P(826, 360)});
    const auto target = visible_color_group(scene, camera, {P(105, 62)}, {P(129, 61)}, kScale, 10);
    REQUIRE(target);
    CHECK(target->cluster.center == P(454, 360));
    CHECK(target->position.x == Approx(105));
    // 대상과 다른 부대 점이 같은 거리 안에 있으면 어느 부대인지 모르므로 고르지 않는다.
    CHECK_FALSE(visible_color_group(scene, camera, {P(105, 62)}, {P(105, 61)}, kScale, 10));
    // 화면 중앙 가림·반경 밖은 고르지 않는다.
    msg::ColorScene covered = scene;
    covered.center_overlay = true;
    CHECK_FALSE(visible_color_group(covered, camera, {P(105, 62)}, {}, kScale, 10));
    CHECK_FALSE(visible_color_group(scene, camera, {P(60, 61)}, {}, kScale, 10));
}

TEST_CASE("camera profiles learn with an exponential moving average and survive a json round trip") {
    CameraProfiles profiles;
    const ProfileKey key{6, 9, 0};
    profiles.learn(ProfileSample{key, -300, -180, false, 0}, 0.2);
    const CameraProfile* entry = profiles.find(key);
    REQUIRE(entry);
    CHECK(entry->h_arrow == "left");
    CHECK(entry->h_ms == 300);
    CHECK(entry->v_arrow == "up");
    CHECK(entry->v_ms == 180);
    // 두 번째부터는 0.8 × 이전 + 0.2 × 새 값(§7-2 의 표: 300 → 350 이면 310).
    profiles.learn(ProfileSample{key, -350, std::nullopt, true, 0}, 0.2);
    profiles.learn(ProfileSample{key, -340, -180, true, 2}, 0.2);
    entry = profiles.find(key);
    CHECK(entry->h_ms == 316);
    CHECK(entry->v_ms == 180);
    CHECK(entry->samples == 3);
    CHECK(entry->success == 1);
    CHECK(entry->failure == 1);
    CHECK(entry->extra_moves == 2);
    const CameraProfiles copy = CameraProfiles::from_json(profiles.to_json());
    REQUIRE(copy.find(key));
    CHECK(copy.find(key)->h_ms == 316);
    CHECK(copy.find(key)->failure == 1);
    CHECK(CameraProfiles::from_json(json{{"profiles", {json{{"me", "x"}}}}}).entries().empty());
}

TEST_CASE("color battle aims at the color squad near the target dots with the white box") {
    ColorBattle battle(1);
    battle.lock(P(105, 61));
    REQUIRE(battle.start(1));  // 시작 시퀀스(6시: 위 100ms)
    battle.complete(1.05);
    // 시작 화살표로 시점이 3px 위로 갔다. 대상 점(105,61)은 화면 (454, 408) 에 보인다.
    const auto sequence = battle.next(color_obs(1.15, P(117, 58), motion_at(0, 0)), 1.16, scene_with({P(454, 408)}));
    REQUIRE(sequence);
    common::validate_sequence(*sequence, 1920, 1080);
    CHECK(battle->attack_pending);
    CHECK(battle->last_aim["mode"] == "color");
    CHECK(battle->last_aim["camera_source"] == "white_box");
    // 몬스터 (681, 612) 에서 화면 밖 아군 (960, 1212) 쪽으로 200px 당긴 점.
    const msg::PointI aim = first_goto(*sequence);
    CHECK(aim == msg::PointI{battle->last_aim["desktop_aim"][0].get<int>(), battle->last_aim["desktop_aim"][1].get<int>()});
    CHECK(battle->last_aim["applied_lead_px"].get<double>() == Approx(200).margin(1));
    CHECK(battle->last_aim["line_error_px"].get<double>() < 1);
    CHECK(battle->overlay_serial == 1);
    CHECK(battle->last_overlay["aim"] == json::array({aim.x, aim.y}));
}

TEST_CASE("color battle keeps going on the motion sum when the white box disappears") {
    ColorBattle battle(1);
    battle.lock(P(60, 61));
    REQUIRE(battle.start(1));
    battle.complete(1.05);
    // 흰 사각형으로 기준을 잡았지만 대상은 화면 밖이라 왼쪽으로 옮긴다.
    const auto move = battle.next(color_obs(1.15, P(117, 58), motion_at(0, 0)), 1.16, scene_with({}));
    REQUIRE(move);
    CHECK(non_wait(*move).at(0) == json{{"keydown", "left"}});
    battle.complete(1.3);
    // 이번 프레임에는 흰 사각형이 없다. 배경 이동량으로 카메라가 왼쪽 800 frame px(약 51.6 미니맵 px) 간 것을 안다.
    const auto sequence = battle.next(color_obs(1.5, std::nullopt, motion_at(-800, 0)), 1.52, scene_with({P(556, 408)}));
    REQUIRE(sequence);
    CHECK(battle->attack_pending);
    CHECK(battle->last_aim["camera_source"] == "motion");
}

TEST_CASE("color battle waits instead of guessing when no camera clue is left") {
    ColorBattle battle(1);
    battle.lock(P(105, 61));
    REQUIRE(battle.start(1));
    battle.complete(1.05);
    CHECK_FALSE(battle.next(color_obs(1.15, std::nullopt, std::nullopt), 1.16, scene_with({P(454, 408)})));
    CHECK(battle->detail == "9시 · 시야 위치 확인 대기 · 흰 사각형·테두리·이동량 모두 없음");
}

TEST_CASE("color battle records a profile sample from the start view to the target view") {
    ColorBattle battle(1);
    battle->rates = {{"left", {0.05}}, {"up", {0.03}}};
    battle.lock(P(105, 61));
    REQUIRE(battle.start(1));
    battle.complete(1.05);
    REQUIRE(battle.next(color_obs(1.15, P(117, 58), motion_at(0, 0)), 1.16, scene_with({P(454, 408)})));
    REQUIRE(battle->profile_samples.size() == 1);
    const auto& sample = battle->profile_samples[0];
    CHECK(sample.key == ProfileKey{6, 9, 0});
    // 대상 부대 중심 미니맵 (105, 61) − 배치 확정 시야 (117, 61) = 왼쪽 12px → 12 / 0.05 = 240ms, 세로 이동 없음.
    REQUIRE(sample.h_signed_ms);
    CHECK(*sample.h_signed_ms == -240);
    REQUIRE(sample.v_signed_ms);
    CHECK(*sample.v_signed_ms == 0);
}

TEST_CASE("color battle sends the learned profile with the opening and cancels the opening arrow") {
    ColorBattle battle(1);
    battle.profiles.put(ProfileKey{6, 9, 0}, CameraProfile{"left", 300, "", 0});
    battle.lock(P(60, 61));
    const auto opening = battle.start(1);
    REQUIRE(opening);
    common::validate_sequence(*opening, 1920, 1080);
    const json pressed = non_wait(*opening);
    // 시작 시퀀스의 위 100ms 를 되돌리려고 아래 100ms 를, 표의 왼쪽 300ms 와 함께 누른다.
    CHECK(std::find(pressed.begin(), pressed.end(), json{{"keydown", "left"}}) != pressed.end());
    CHECK(std::find(pressed.begin(), pressed.end(), json{{"keydown", "down"}}) != pressed.end());
    CHECK(battle->color_approach.profile_used);
    CHECK(battle->color_approach.moves == 1);
}

TEST_CASE("color battle retreats when the extra move limit is used up") {
    ColorBattle battle(1);
    battle.settings.data["color"]["max_extra_moves"] = 1;
    battle.lock(P(20, 61));
    REQUIRE(battle.start(1));
    battle.complete(1.05);
    double t = 1.15;
    // 첫 이동 + 추가 이동 1회까지는 보내고, 그다음은 퇴각(Esc)이다.
    for (int i = 0; i < 2; ++i) {
        const auto move = battle.next(color_obs(t, P(117, 58), motion_at(0, 0)), t + .01, scene_with({}));
        REQUIRE(move);
        CHECK_FALSE(battle->finished);
        battle.complete(t + .1);
        t += .5;
    }
    const auto retreat = battle.next(color_obs(t, P(117, 58), motion_at(0, 0)), t + .01, scene_with({}));
    REQUIRE(retreat);
    CHECK(battle->finished);
    CHECK(*retreat == json::array({json{{"keyboard", "esc"}}}));
}

TEST_CASE("color battle aims from the ally center fixed at the pattern even when one ally walks") {
    ColorBattle battle(1);
    battle->set_pattern(6, {9, 3}, {P(116, 86), P(118, 86), P(117, 87), P(117, 85)},
                        obs(1, P(117, 61), {{9, {P(105, 61)}}, {3, {P(176, 61)}}}));
    REQUIRE(battle.start(1));
    battle.complete(1.05);
    // 아군 한 명이 (125, 80) 으로 걸어 나간 프레임에서도 기준점은 배치 확정 때의 (117, 86) 이다.
    Observation moved = color_obs(1.15, P(117, 58), motion_at(0, 0));
    moved.groups = {{6, {P(116, 86), P(125, 80), P(117, 87), P(117, 85)}}};
    REQUIRE(battle.next(moved, 1.16, scene_with({P(454, 408)})));
    CHECK(battle->last_aim["ally_minimap"] == json::array({117.0, 86.0}));
}

TEST_CASE("color battle attacks a relaxed match but does not learn from it") {
    ColorBattle battle(1);
    battle->rates = {{"left", {0.05}}, {"up", {0.03}}};
    battle.lock(P(90, 61));
    REQUIRE(battle.start(1));
    battle.complete(1.05);
    // 화면 (454, 408) 의 묶음은 대상 점 (90, 61) 에서 15px 떨어져 있지만 다른 부대보다 확실히 대상 쪽이다.
    REQUIRE(battle.next(color_obs(1.15, P(117, 58), motion_at(0, 0)), 1.16, scene_with({P(454, 408)})));
    CHECK(battle->attack_pending);
    CHECK(battle->last_aim["association"] == "relaxed");
    CHECK(battle->profile_samples.empty());
}

TEST_CASE("color battle bridges the first move on the motion sum started at the pattern frame") {
    ColorBattle battle(1);
    // 배치 확정 프레임부터 이동량을 잰다(epoch 0, 누적 0).
    Observation pattern = obs(1, P(117, 61), {{6, {P(117, 86)}}, {9, {P(105, 61)}}, {3, {P(176, 61)}}});
    pattern.motion = motion_at(0, 0);
    battle->set_pattern(6, {9, 3}, {P(117, 86)}, pattern);
    REQUIRE(battle.start(1));
    battle.complete(1.05);
    // 첫 카메라 프레임에 흰 사각형·테두리가 없어도, 시작 화살표로 위 48 frame px(3 미니맵 px) 간 것을 이동량으로 안다.
    const auto sequence = battle.next(color_obs(1.15, std::nullopt, motion_at(0, -48)), 1.16, scene_with({P(454, 408)}));
    REQUIRE(sequence);
    CHECK(battle->last_aim["camera_source"] == "motion");
    CHECK(battle->last_aim["center"] == json::array({117.0, 58.0}));
}

TEST_CASE("color mode is fixed when the battle starts") {
    BattleInputs settings;
    BattleCamera hp(BattleKey{1, 1, 1}, 1, settings);
    settings.data["battle_mode"] = common::kBattleModeColor;
    CHECK_FALSE(hp.color_mode);
    BattleCamera color(BattleKey{1, 1, 2}, 1, settings);
    CHECK(color.color_mode);
}

TEST_CASE("video policy sends color reading conditions for the pattern and camera readings") {
    VideoPolicy policy;
    VideoInput input;
    input.battle_active = true;
    input.battle_key = BattleKey{1, 1, 1};
    input.color = msg::ColorDetectParams{};
    auto first = policy.update(input);
    REQUIRE(first);
    CHECK(first->mode == msg::ReadingMode::Pattern);
    CHECK(first->color);  // 배치 확정 전부터 배경 이동량을 잰다
    input.has_pattern = true;
    auto camera = policy.update(input);
    REQUIRE(camera);
    REQUIRE(camera->color);
    // 색 범위를 바꾸면 조건이 바뀐 것이라 새 policy_id 로 다시 보낸다.
    input.color->h_min = 120;
    auto changed = policy.update(input);
    REQUIRE(changed);
    CHECK(changed->policy_id == camera->policy_id + 1);
    CHECK_FALSE(policy.update(input));
}

TEST_CASE("battle inputs upgrade keeps old files in hp mode and fills color defaults") {
    const json upgraded = upgrade_battle_inputs(json{{"start", json::array()}, {"color", {{"h_min", 100}}}});
    CHECK(upgraded["battle_mode"] == "hp");
    CHECK(upgraded["color"]["h_min"] == 100);
    CHECK(upgraded["color"]["h_max"] == 160);
    json bad = default_battle_inputs();
    bad["color"]["min_area"] = 0;
    CHECK_THROWS_AS(validate_battle_inputs(bad), DecisionError);
}

#include "engine_fixture.hpp"

TEST_CASE("saving a camera profile from the screen stores the table and shows it back") {
    EngineFixture f;
    bus::Recorder<msg::CameraProfilesView> shown{f.bus};
    msg::SaveCameraProfile command;
    command.me = 6;
    command.target = 9;
    command.order = 0;
    command.h_arrow = "left";
    command.h_ms = 320;
    command.v_arrow = "up";
    command.v_ms = 180;
    CHECK(f.command(command).ok);
    REQUIRE_FALSE(f.saves.messages.empty());
    CHECK(f.saves.last().name == msg::ConfigName::CameraProfiles);
    const json expected = {{"me", 6},       {"target", 9},     {"order", 0},   {"h_arrow", "left"},
                           {"h_ms", 320},   {"v_arrow", "up"}, {"v_ms", 180},  {"samples", 1},
                           {"success", 0},  {"failure", 0},    {"extra_moves", 0}};
    CHECK(f.saves.last().data == json{{"profiles", json::array({expected})}});
    REQUIRE_FALSE(shown.messages.empty());
    CHECK(shown.last().data == f.saves.last().data);
    // 틀린 칸은 문구로 거절하고 표를 바꾸지 않는다.
    command.target = 6;
    const auto refused = f.command(command);
    CHECK_FALSE(refused.ok);
    CHECK(refused.error == "아군·대상 방향은 서로 다른 3·6·9·12시여야 합니다.");
    msg::ResetCameraProfiles reset;
    CHECK(f.command(reset).ok);
    CHECK(f.saves.last().data == json{{"profiles", json::array()}});
}

TEST_CASE("a broken camera profile file starts an empty table") {
    EngineFixture f;
    bus::Recorder<msg::CameraProfilesView> shown{f.bus};
    f.bus.publish(msg::ConfigLoaded{msg::ConfigName::CameraProfiles, true, nullptr, "JSON 오류"});
    f.bus.dispatch();
    REQUIRE_FALSE(shown.messages.empty());
    CHECK(shown.last().data == json{{"profiles", json::array()}});
}
