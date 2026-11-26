// 필드 자동 우클릭(Hunter) 시나리오 테스트(legacy/tests/test_pi_app.py HuntTests, test_targeting.py 를 옮긴 것).
// 엔진을 버스에 붙여 상태·시각을 메시지로 넣고, 제출은 SubmitSequence 로 받고 결과는 SequenceFinished 로 준다.
// 상태 계층이 패킷으로 만들던 상태(전투 결과 복원·짝 신호 등)는 그 결과 스냅숏을 직접 만들어 넣는다(상태 계층 테스트가 따로 본다).
#include <catch2/catch_test_macros.hpp>

#include "decide/targeting.hpp"
#include "engine_fixture.hpp"

using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;

namespace {

// HuntFixture 는 Python HuntTests.setUp 과 같은 상태입니다: 사냥 켜짐·전투 준비 끝, 몬스터 2·3 과 유저 4.
struct HuntFixture : EngineFixture {
    HuntFixture() {
        hid(true, true, true);
        auto& mapping = engine.mapping();
        mapping.y_offset = 10;
        mapping.x_coeff = std::array<double, 3>{10, 0, 500};
        mapping.y_coeff = std::array<double, 3>{0, 5, 400};
        state.entities.push_back(entity(2, 14, 0, 100, 0x44, std::nullopt, 100));
        state.entities.push_back(entity(3, 11, 10, 100, 0x44, std::nullopt, 100));
        state.entities.push_back(entity(4, 10, 0, 100, 0x42));  // 유저(0x42)는 절대 대상이 되지 않는다
        publish_state();
        auto& hunter = engine.hunter();
        hunter.enabled = true;
        hunter.field_character = CharacterKey{state.capture_epoch, state.session, state.player};
        hunter.prepared_epoch = state.combat_epoch;
    }
    std::size_t calls() const { return submits.size(); }
    const msg::Json& call(std::size_t index) const { return submits.messages.at(index).steps; }
};

json goto_json(int x, int y) { return json{{"goto", {{"x", x}, {"y", y}}}}; }

}  // namespace

TEST_CASE("hunter clicks the nearest monster with the y offset and waits for the jittered interval") {
    HuntFixture f;
    f.tick(1);
    CHECK(f.random->uniform_calls == std::vector<std::pair<double, double>>{{.70, .80}});
    REQUIRE(f.calls() == 1);
    CHECK(f.call(0)[0] == goto_json(970, 550));
    CHECK(f.call(0).back() == json{{"click", 1}});
    CHECK(f.submits.last().owner == msg::InputOwner::Hunter);
    CHECK_FALSE(f.submits.last().jitter);
    f.tick(1.11);
    CHECK(f.calls() == 1);
    f.finish(ok_result());
    f.tick(1.29);
    f.tick(1.74);
    CHECK(f.calls() == 1);
    f.tick(1.75);
    CHECK(f.calls() == 2);
}

TEST_CASE("clicked monster type survives a battle and rejects closer different or unknown monsters") {
    HuntFixture f;
    find_entity(f.state, 3)->subtype = 5;
    f.publish_state();
    f.tick(1);
    f.finish(ok_result());
    f.state.battle = true;
    f.publish_state();
    f.tick(1.31);
    REQUIRE(f.engine.hunter().last_clicked_type);
    CHECK(*f.engine.hunter().last_clicked_type == MonsterType{0x44, 5});
    f.state.battle = false;
    remove_entity(f.state, 3);
    f.state.entities.push_back(entity(6, 11, 10, 100, 0x44, 4, 100));
    f.state.entities.push_back(entity(7, 11, 11, 100, std::nullopt, std::nullopt, 100));
    f.publish_state();
    f.tick(2);
    CHECK(f.calls() == 1);
    f.state.entities.push_back(entity(8, 15, 10, 100, 0x44, 5, 100));
    f.publish_state();
    f.tick(2.1);
    CHECK(f.engine.hunter().target_id == std::optional<std::uint16_t>(8));
}

TEST_CASE("first result after a battle repopulates a matching moving monster as the next target") {
    // Python: 0x0FA4 결과 스냅숏의 compact 엔트리로 복원된 몬스터 두 개가 이어서 움직인 뒤의 상태.
    HuntFixture f;
    const std::uint16_t matching = 0xA13A, different = 0xB093;
    f.engine.hunter().last_clicked_type = MonsterType{0x49, 0x8A};
    f.state.battle_number = 1;
    f.state.ended_until_mono = 5;
    f.state.entities.push_back(entity(different, 11, 10, 103, 0x49, 0x84, 103));
    f.state.entities.push_back(entity(matching, 15, 10, 103, 0x49, 0x8A, 103));
    f.publish_state();
    f.tick(5.1, 103);
    CHECK(f.engine.hunter().target_id == std::optional<std::uint16_t>(matching));
    CHECK(f.call(f.calls() - 1).back() == json{{"click", 1}});
}

TEST_CASE("position only return recovers a verified field type without reusing old coordinates") {
    HuntFixture f;
    const std::uint16_t matching = 0x9BE0, replaced = 0x9DCA;
    f.engine.hunter().last_clicked_type = MonsterType{0x48, 3};
    f.state.battle_number = 1;
    f.state.ended_until_mono = 5;
    // 상태 계층이 복원한 결과: matching 은 유형을 되찾고 105 에 실제로 움직였고, replaced 는 유형을 잃었다.
    f.state.entities.push_back(entity(matching, 14, 10, 105, 0x48, 3, 105));
    f.state.entities.push_back(entity(replaced, 12, 10, 105, std::nullopt, std::nullopt, 105));
    f.publish_state();
    f.tick(5.1, 105);
    CHECK(f.engine.hunter().target_id == std::optional<std::uint16_t>(matching));
}

TEST_CASE("confirmed manual battle adopts the new monster type and ignores other players' targets") {
    HuntFixture f;
    const std::uint16_t new_target = 0x9BE0, other_target = 0x9DCA, same_type = 0xB220;
    f.engine.hunter().last_clicked_type = MonsterType{0x48, 3};
    f.state.entities.push_back(entity(new_target, 13, 10, 101, 0x48, 110));
    f.state.entities.push_back(entity(other_target, 13, 10, 101, 0x48, 3));
    f.state.entities.push_back(entity(same_type, 13, 10, 101, 0x48, 110));
    find_entity(f.state, other_target)->engagement = msg::Engagement{5, 103.005, 11};
    f.state.battle = true;
    f.state.battle_number = 1;
    f.state.battle_target = msg::BattleTarget{new_target, 0x48, 110};
    f.publish_state();
    f.tick(1, 106.5);
    CHECK(*f.engine.hunter().last_clicked_type == MonsterType{0x48, 110});
    CHECK(f.calls() == 0);
    f.state.battle = false;
    f.state.ended_until_mono = 5;
    auto* same = find_entity(f.state, same_type);
    same->x = 14;
    same->seen = 112;
    same->moved_at = 112;
    auto* other = find_entity(f.state, other_target);
    other->x = 13;
    other->seen = 112;
    other->moved_at = 112;
    f.publish_state();
    f.tick(5.1, 112);
    CHECK(f.engine.hunter().target_id == std::optional<std::uint16_t>(same_type));
}

TEST_CASE("hunter sends nothing for low satiety, missing BLE, closed connection or after stop") {
    HuntFixture f;
    f.engine.hunter().min_satiety = 1;
    f.state.satiety = 0;
    f.publish_state();
    f.tick(1);
    REQUIRE(f.calls() == 1);
    CHECK(f.call(0)[0] == json{{"keyboard", "i"}});
    f.finish(ok_result());
    f.state.satiety = 2500;
    f.publish_state();
    f.hid(false, false, false);
    f.tick(2);
    CHECK(f.calls() == 1);
    f.hid(true, true, true);
    f.state.connection_closed = true;
    f.publish_state();
    f.tick(3, 116);
    CHECK(f.calls() == 1);
    CHECK(f.command(msg::StopInputs{}).ok);
    f.tick(4);
    CHECK(f.calls() == 1);
}

TEST_CASE("battle cancels the running click without disarming the hunter") {
    HuntFixture f;
    f.tick(1);
    f.state.battle = true;
    f.publish_state();
    f.tick(2);
    CHECK(f.cancels.size() > 0);
    f.finish(result(msg::SequenceStatus::Cancelled, 0, "stopped"));
    f.tick(3);
    CHECK(f.engine.hunter().enabled);
    CHECK(f.calls() == 1);
}

TEST_CASE("movement freshness expiring during the cursor wait does not cancel the click") {
    HuntFixture f;
    f.tick(1, 100.49);
    CHECK(f.call(0).back() == json{{"click", 1}});
    f.tick(1.08, 100.57);
    CHECK(f.cancels.empty());
}

TEST_CASE("transport failure disables the hunter") {
    HuntFixture f;
    f.tick(1);
    f.finish(result(msg::SequenceStatus::Failed, 0, "disconnected"));
    f.tick(2);
    CHECK_FALSE(f.engine.hunter().enabled);
}

TEST_CASE("unconfirmed cursor skips one click without disabling or locking the type") {
    HuntFixture f;
    f.tick(1);
    f.finish(result(msg::SequenceStatus::CursorUnconfirmed, 0, "actual (50,60)"));
    f.logs.clear();
    f.tick(2);
    CHECK(f.logged("actual (50,60)"));
    CHECK(f.engine.hunter().enabled);
    CHECK_FALSE(f.engine.hunter().last_clicked_type);
    f.tick(2.99);
    CHECK(f.calls() == 1);
    f.tick(3);
    CHECK(f.calls() == 2);
}

TEST_CASE("stationary entities do not expire and unknown satiety allows clicking") {
    HuntFixture f;
    f.state.satiety.reset();
    auto* monster = find_entity(f.state, 3);
    monster->x = 12;
    monster->seen = 9999.7;
    monster->moved_at = 9999.7;
    f.publish_state();
    f.tick(1, 10000);
    CHECK(f.calls() == 1);
}

TEST_CASE("unknown combat mode presses a then waits for my packet and prepares with f before clicking") {
    HuntFixture f;
    f.state.combat.reset();
    f.state.entities = {f.state.entities[0], entity(0x8001, 11, 10, 100, 0x44, std::nullopt, 100)};
    f.publish_state();
    CHECK(f.state.phase == msg::Phase::FieldUnconfirmed);
    f.tick(1);
    f.finish(ok_result());
    // 다른 객체(2)의 전투모드 패킷은 상태를 바꾸지 않는다.
    f.tick(2);
    REQUIRE(f.calls() == 1);
    CHECK(f.call(0) == json::array({json{{"keyboard", "a"}}}));
    f.state.combat = true;
    f.state.combat_epoch = 2;
    f.publish_state();
    f.tick(2.5);
    CHECK(f.calls() == 1);
    f.tick(3);
    CHECK(f.call(f.calls() - 1) == json::array({json{{"keyboard", "f"}}}));
    f.tick(3.5);
    CHECK(f.calls() == 2);
    f.finish(ok_result());
    f.tick(6);
    CHECK(f.call(f.calls() - 1).back() == json{{"click", 1}});
}

TEST_CASE("explicitly disabled combat mode never clicks and retries a at the retry interval") {
    HuntFixture f;
    f.state.combat = false;
    f.publish_state();
    f.tick(1);
    REQUIRE(f.calls() == 1);
    CHECK(f.call(0) == json::array({json{{"keyboard", "a"}}}));
    f.finish(ok_result());
    f.tick(3.99);
    CHECK(f.calls() == 1);
    f.tick(4);
    REQUIRE(f.calls() == 2);
    CHECK(f.call(1) == json::array({json{{"keyboard", "a"}}}));
}

TEST_CASE("satiety recovery rolls once per lower band and uses the satiety json") {
    HuntFixture f;
    f.state.entities = {f.state.entities[0]};
    f.random->randoms = {.5, .79};
    int stamp = 0;
    for (int satiety : {2001, 2000, 1900, 1000, 999, 500, 499, 450}) {
        ++stamp;
        f.state.satiety = satiety;
        f.publish_state();
        f.tick(stamp);
        if (f.engine.hunter().running()) f.finish(ok_result());
    }
    CHECK(f.random->random_calls == 2);
    REQUIRE(f.calls() == 2);
    CHECK(f.call(0)[0] == json{{"keyboard", "i"}});
    CHECK(f.call(0) == f.call(1));
    CHECK(f.call(0) == satiety_file());
}

TEST_CASE("five minutes on the field runs escape twice and then the satiety sequence") {
    HuntFixture f;
    f.state.entities = {f.state.entities[0]};
    f.publish_state();
    f.tick(10);
    f.tick(309.99);
    CHECK(f.calls() == 0);
    f.tick(310);
    REQUIRE(f.calls() == 1);
    const auto& steps = f.call(0);
    CHECK(json(std::vector<json>(steps.begin(), steps.begin() + 4)) ==
          json::array({json{{"keyboard", "esc"}}, json{{"wait", 2000}}, json{{"keyboard", "esc"}}, json{{"wait", 250}}}));
    CHECK(json(std::vector<json>(steps.begin() + 4, steps.end())) == f.engine.hunter().satiety_sequence());
    f.finish(ok_result());
    f.tick(315);
    f.tick(400);
    CHECK(f.calls() == 1);
}

TEST_CASE("hunter clicks only the nearest eligible monster and cancels when it gets a battle signal") {
    EngineFixture f;
    f.hid(true, true, true);
    f.state.combat_epoch = 0;
    f.state.satiety.reset();
    f.state.entities = {entity(1, 10, 10, 100), entity(0x8001, 13, 10, 100.1, 0x44, std::nullopt, 100.1),
                        entity(2, 11, 10, 100, 0x42, std::nullopt, 100.1),
                        entity(3, 11, 10, 100, 0x44),  // 더 가깝지만 움직이지 않았다
                        entity(0x8002, 11, 10, 100, 0x44, std::nullopt, 100.1)};
    f.publish_state();
    f.engine.mapping().x_coeff = std::array<double, 3>{10, 0, 960};
    f.engine.mapping().y_coeff = std::array<double, 3>{0, 5, 540};
    auto& hunter = f.engine.hunter();
    hunter.enabled = true;
    hunter.field_character = CharacterKey{f.state.capture_epoch, f.state.session, f.state.player};
    hunter.prepared_epoch = f.state.combat_epoch;
    f.tick(1, 100.2);
    CHECK(hunter.target_id == std::optional<std::uint16_t>(0x8002));
    CHECK(f.submits.last().steps[0] == goto_json(970, 460));  // 기본 -80 우클릭 보정
    find_entity(f.state, 0x8002)->wait_signal_at = 100.25;
    find_entity(f.state, 0x8002)->engagement = msg::Engagement{std::nullopt, 100.25, 2};
    f.publish_state();
    f.tick(1.1, 100.3);
    CHECK(f.cancels.size() > 0);
}

TEST_CASE("first sighting and unchanged refresh are not movement") {
    msg::StateSnapshot world = ready_state();
    auto monster = entity(0x8001, 12, 10, 100.2, 0x44);
    CHECK(exclusion_reason(world, monster, 100.3) == std::optional<std::string>("최근 0.5초 내 실제 이동 없음"));
    monster.moved_at = 100.3;
    CHECK(exclusion_reason(world, monster, 100.9));
}

TEST_CASE("only movement inside the half second window makes a candidate") {
    msg::StateSnapshot world = ready_state();
    const auto monster = entity(0x8001, 13, 10, 100.1, 0x44, std::nullopt, 100.1);
    CHECK_FALSE(exclusion_reason(world, monster, 100.6));
    CHECK(exclusion_reason(world, monster, 100.601));
    CHECK(exclusion_reason(world, monster, 100.0));  // 미래 시각의 이동도 제외한다
}

TEST_CASE("users are excluded and unclassified objects are monster candidates") {
    msg::StateSnapshot world = ready_state();
    auto monster = entity(0x8001, 13, 10, 100.1, 0x44, std::nullopt, 100.1);
    for (int code : {0x42, 0x43}) {
        monster.type_code = code;
        CHECK(exclusion_reason(world, monster, 100.2) == std::optional<std::string>("유저"));
    }
    for (std::optional<int> code : {std::optional<int>(), std::optional<int>(0x99), std::optional<int>(0x44),
                                    std::optional<int>(0x48), std::optional<int>(0x4A), std::optional<int>(0x4D)}) {
        monster.type_code = code;
        CHECK_FALSE(exclusion_reason(world, monster, 100.2));
    }
    CHECK(exclusion_reason(world, *world.own(), 100.2) == std::optional<std::string>("내 캐릭터"));
}

TEST_CASE("battle signals exclude even a recently moving monster") {
    msg::StateSnapshot world = ready_state();
    auto monster = entity(0x8001, 14, 10, 100.4, 0x44, std::nullopt, 100.4);
    monster.engagement = msg::Engagement{std::nullopt, 100.2, 2};
    CHECK(exclusion_reason(world, monster, 100.4) == std::optional<std::string>("상대 미확인 전투/대기 신호 · 클릭 제외"));
    monster.engagement = msg::Engagement{2, 100.2, 11};
    CHECK(exclusion_reason(world, monster, 110)->find("다른 유저") == 0);
    monster.engagement = msg::Engagement{1, 100.2, 11};
    CHECK(exclusion_reason(world, monster, 110)->find("자기 캐릭터") == 0);
    monster.engagement.reset();
    monster.wait_signal_at = 100.2;
    CHECK(exclusion_reason(world, monster, 100.4) == std::optional<std::string>("직접 전투 대기 신호 · 클릭 제외"));
    monster.wait_signal_at.reset();
    monster.paired_signal_at = 100;
    CHECK(exclusion_reason(world, monster, 100.4) == std::optional<std::string>("유저-몬스터 연속 신호 · 클릭 제외"));
    CHECK_FALSE(battle_exclusion_reason(world, monster, 111.1));
}
