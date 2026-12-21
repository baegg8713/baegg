// 필드 자동 우클릭(Hunter) 시나리오 테스트(legacy/tests/test_pi_app.py HuntTests, test_targeting.py 를 옮긴 것).
// 엔진을 버스에 붙여 상태·시각을 메시지로 넣고, 제출은 SubmitSequence 로 받고 결과는 SequenceFinished 로 준다.
// 상태 계층이 패킷으로 만들던 상태(전투 결과 복원·짝 신호 등)는 그 결과 스냅숏을 직접 만들어 넣는다(상태 계층 테스트가 따로 본다).
/*
 * [파일 개요] tests/decide/test_hunter.cpp
 * (앱으로서 설명) 필드 자동 사냥(Hunter)의 판단 규칙을 시험한다: 가장 가까운 같은 유형 몬스터를 우클릭,
 *   유저·교전 중·안 움직이는 대상 제외, 포만감 회복 시퀀스, 전투모드(A 키) 준비, 20초 정체 복구, 실패 시 사냥 끄기.
 * (개발지식을 위한 설명) HuntFixture 가 "보정 끝·BLE 연결·몬스터 2,3 과 유저 4" 장면을 만든다.
 *   흐름: f.tick(시각) → 엔진이 SubmitSequence 를 냄 → f.finish(결과) 로 HID 결과를 돌려줌 → 다음 tick 에서 결과를 반영.
 *   제출 간격 0.70~0.80초의 무작위 값은 FixedRandom 의 uniform_default(0.75)로 고정되어 결과가 늘 같다.
 *   기대 좌표는 계수(10, 5)와 y_offset(10)으로 손계산할 수 있게 일부러 단순한 숫자를 쓴다.
 */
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
    }
    // (언어/문법 설명) 멤버 함수 뒤의 const 는 이 함수가 객체를 바꾸지 않는다는 약속이다(const fixture 에서도 부를 수 있다).
    std::size_t calls() const { return submits.size(); }
    const msg::Json& call(std::size_t index) const { return submits.messages.at(index).steps; }
};

json goto_json(int x, int y) { return json{{"goto", {{"x", x}, {"y", y}}}}; }

}  // namespace

// (앱으로서 설명) 가장 가까운 몬스터를 Y 보정을 더한 좌표로 우클릭하고, 다음 클릭까지 0.9~1.1초에서 추첨한 간격을 기다린다.
TEST_CASE("hunter clicks the nearest monster with the y offset and waits the jittered interval") {
    HuntFixture f;
    f.random->uniforms = {1.05};
    f.tick(1);
    CHECK(f.random->uniform_calls == std::vector<std::pair<double, double>>{{.9, 1.1}});
    REQUIRE(f.calls() == 1);
    CHECK(f.call(0)[0] == goto_json(970, 550));
    CHECK(f.call(0).back() == json{{"click", 1}});
    CHECK(f.submits.last().owner == msg::InputOwner::Hunter);
    CHECK_FALSE(f.submits.last().jitter);
    f.tick(1.11);
    CHECK(f.calls() == 1);
    f.finish(ok_result());
    f.tick(1.29);
    f.tick(2.04);
    CHECK(f.calls() == 1);
    f.tick(2.05);
    CHECK(f.calls() == 2);
}

// (앱으로서 설명) 하위 유형을 모르는 같은 유형 코드의 몬스터, 이름이 같은 몬스터는 같은 종류로 보고 계속 누른다.
TEST_CASE("monsters with an unknown subtype or the same name match the clicked type") {
    const MonsterType base{0x44, 5, "산적"};
    CHECK(MonsterType{0x44, std::nullopt, ""}.matches(base));
    CHECK(MonsterType{0x44, 5, ""}.matches(base));
    CHECK(MonsterType{0x48, 2, "산적"}.matches(base));
    CHECK_FALSE(MonsterType{0x44, 6, ""}.matches(base));
    CHECK_FALSE(MonsterType{0x48, std::nullopt, "도깨비"}.matches(base));
}

// (앱으로서 설명) 한 번 클릭한 몬스터 유형을 기준으로 기억해, 더 가까워도 다른 유형·미확인 유형은 고르지 않는다.
TEST_CASE("clicked monster type survives a battle and rejects closer different or unknown monsters") {
    HuntFixture f;
    find_entity(f.state, 2)->subtype = 9;   // 하위 유형이 다른 같은 코드 몬스터(모르는 하위 유형은 같은 종류로 본다)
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

// (앱으로서 설명) 전투 뒤 첫 결과로 같은 유형의 움직이는 몬스터를 다음 대상으로 다시 채운다.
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

// (앱으로서 설명) 위치 패킷만 받은 객체도 확인된 필드 유형을 복원하되 옛 좌표는 다시 쓰지 않는다.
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

// (앱으로서 설명) 수동으로 시작한 전투의 상대 유형을 새 기준으로 삼고, 다른 유저가 싸우는 대상은 무시한다.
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

TEST_CASE("0x4B manual battle switches hunting from subtype 60 to 58 only") {
    HuntFixture f;
    f.engine.hunter().last_clicked_type = MonsterType{0x4B, 60};
    f.state.battle = true;
    f.state.battle_number = 1;
    f.state.battle_target = msg::BattleTarget{0x9692, 0x4B, 58};
    f.publish_state();
    f.tick(1, 106.5);
    REQUIRE(f.engine.hunter().last_clicked_type);
    CHECK(*f.engine.hunter().last_clicked_type == MonsterType{0x4B, 58});
    f.state.battle = false;
    f.state.ended_until_mono = 5;
    f.state.entities.push_back(entity(0xB201, 11, 10, 112, 0x4B, 60, 112));
    f.state.entities.push_back(entity(0xB202, 12, 10, 112, 0x4B, 68, 112));
    f.state.entities.push_back(entity(0xB74A, 14, 10, 112, 0x4B, 58, 112));
    f.publish_state();
    f.tick(5.1, 112);
    CHECK(f.engine.hunter().target_id == 0xB74A);
}

// (앱으로서 설명) 포만감 부족·BLE 끊김·연결 종료·사냥 중지 상태에서는 아무 입력도 보내지 않는다.
TEST_CASE("hunter sends nothing for low satiety, missing BLE, closed connection or after stop") {
    HuntFixture f;
    f.engine.hunter().min_satiety = 1;
    f.state.satiety = 0;
    f.publish_state();
    f.tick(1);
    REQUIRE(f.calls() == 1);
    CHECK(f.call(0)[0] == json{{"wait", 1500}});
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

// (앱으로서 설명) 전투가 시작되면 실행 중인 클릭은 취소하지만 사냥 자체는 켜 둔다.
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

// (앱으로서 설명) 커서 확인을 기다리는 사이 '최근 이동' 기준이 지나도 클릭을 취소하지 않는다.
TEST_CASE("movement freshness expiring during the cursor wait does not cancel the click") {
    HuntFixture f;
    f.tick(1, 100.49);
    CHECK(f.call(0).back() == json{{"click", 1}});
    f.tick(1.08, 100.57);
    CHECK(f.cancels.empty());
}

// (앱으로서 설명) BLE 전송 실패(Failed)는 사냥을 끈다(입력이 엉뚱하게 반복되지 않게).
TEST_CASE("transport failure disables the hunter") {
    HuntFixture f;
    f.tick(1);
    f.finish(result(msg::SequenceStatus::Failed, 0, "disconnected"));
    f.tick(2);
    CHECK_FALSE(f.engine.hunter().enabled);
}

// (앱으로서 설명) 커서 위치를 확인하지 못하면 그 클릭 한 번만 건너뛰고 사냥과 유형 기준은 유지한다.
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

// (앱으로서 설명) 정지한 엔티티는 만료되지 않고, 포만감을 모르면 클릭을 허용한다.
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

// (앱으로서 설명) 전투모드를 모르면 A 를 누르고 서버 확인 후 클릭한다.
TEST_CASE("unknown combat mode presses a then waits for my packet before clicking without f") {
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
    REQUIRE(f.calls() == 2);
    CHECK(f.call(1).back() == json{{"click", 1}});
}

// (앱으로서 설명) 전투모드가 명시적으로 꺼져 있으면 클릭하지 않고 정해진 간격으로 A 를 다시 시도한다.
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

// (앱으로서 설명) 포만감이 낮아지는 구간마다 한 번 확률 추첨해 포만감.json 시퀀스를 실행한다.
TEST_CASE("satiety recovery rolls once per lower band and uses the satiety json") {
    HuntFixture f;
    f.state.entities = {f.state.entities[0]};
    f.random->randoms = {.75, .89};
    int stamp = 0;
    for (int satiety : {2001, 2000, 1501, 1500, 1001, 1000, 999}) {
        ++stamp;
        f.state.satiety = satiety;
        f.publish_state();
        f.tick(stamp);
        if (f.engine.hunter().running()) {
            f.finish(ok_result());
            f.tick(stamp + 0.1);
            REQUIRE(f.engine.hunter().awaiting_portraits(stamp + 1.2));
            f.engine.hunter().portraits = msg::PortraitReading{};
            f.engine.hunter().portraits->brightness.fill(100);
            f.tick(stamp + 1.2);
            stamp += 2;
        }
    }
    CHECK(f.random->random_calls == 2);
    REQUIRE(f.calls() == 2);
    CHECK(f.call(0)[0] == json{{"wait", 1500}});
    CHECK(f.call(0) == f.call(1));
    CHECK(f.call(0) == satiety_file());
}

TEST_CASE("20 idle field seconds drain input then run two left clicks and enter exclusively") {
    HuntFixture f;
    f.tick(10);
    REQUIRE(f.calls() == 1);
    f.tick(29.99);
    CHECK(f.cancels.messages.empty());
    f.tick(30);
    REQUIRE_FALSE(f.cancels.messages.empty());
    CHECK(f.calls() == 1);
    f.finish(result(msg::SequenceStatus::Cancelled));
    f.tick(30.01);
    f.tick(30.02);
    REQUIRE(f.calls() == 2);
    const auto enter = json::array({json{{"keyboard", "enter"}}});
    CHECK(f.call(1) == json::parse(R"([{"goto":{"x":1025,"y":625}},{"wait":500},{"click":2},{"wait":500},
                                       {"goto":{"x":1125,"y":593}},{"wait":500},{"click":2},{"wait":500},{"keyboard":"enter"}])"));
    CHECK_FALSE(f.command(msg::RunSequence{0, enter}).ok);
    f.finish(ok_result());
    f.tick(31);
    CHECK(f.command(msg::RunSequence{0, enter}).ok);
}

// (앱으로서 설명) 조건에 맞는 가장 가까운 몬스터만 클릭하고, 그 대상에 전투 신호가 걸리면 취소한다.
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
    f.tick(1, 100.2);
    CHECK(hunter.target_id == std::optional<std::uint16_t>(0x8002));
    CHECK(f.submits.last().steps[0] == goto_json(970, 460));  // 기본 -80 우클릭 보정
    find_entity(f.state, 0x8002)->wait_signal_at = 100.25;
    find_entity(f.state, 0x8002)->engagement = msg::Engagement{std::nullopt, 100.25, 2};
    f.publish_state();
    f.tick(1.1, 100.3);
    CHECK(f.cancels.size() > 0);
}

// (앱으로서 설명) 처음 보이거나 같은 좌표를 다시 받은 것은 '움직임'이 아니다(targeting 판정).
TEST_CASE("first sighting and unchanged refresh are not movement") {
    msg::StateSnapshot world = ready_state();
    auto monster = entity(0x8001, 12, 10, 100.2, 0x44);
    CHECK(exclusion_reason(world, monster, 100.3) == std::optional<std::string>("최근 0.5초 내 실제 이동 없음"));
    monster.moved_at = 100.3;
    CHECK(exclusion_reason(world, monster, 100.9));
}

// (앱으로서 설명) 최근 0.5초 안에 움직인 객체만 후보가 된다(멈춘 몬스터는 이미 다른 사람과 싸우는 중일 수 있다).
TEST_CASE("only movement inside the half second window makes a candidate") {
    msg::StateSnapshot world = ready_state();
    const auto monster = entity(0x8001, 13, 10, 100.1, 0x44, std::nullopt, 100.1);
    CHECK_FALSE(exclusion_reason(world, monster, 100.6));
    CHECK(exclusion_reason(world, monster, 100.601));
    CHECK(exclusion_reason(world, monster, 100.0));  // 미래 시각의 이동도 제외한다
}

// (앱으로서 설명) 유저(0x42)는 제외하고 분류가 없는 객체는 몬스터 후보로 본다.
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

// (앱으로서 설명) 교전·대기 신호가 걸린 몬스터는 최근에 움직였어도 제외한다.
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

namespace {

msg::PortraitReading portraits_of(std::initializer_list<bool> alive) {
    msg::PortraitReading reading;
    reading.brightness.fill(100);
    int slot = 0;
    for (bool value : alive) reading.brightness[slot++] = value ? 100 : 20;
    return reading;
}

const msg::PortraitReading kAllAlive = portraits_of({});

void after_initial_feed(Hunter& hunter) {
    hunter.request_portraits(0);
    hunter.initial_feed_done = true;
    hunter.portrait_baseline = kAllAlive;
}

}  // namespace

TEST_CASE("activation feeds once before requesting the first brightness sample") {
    HuntFixture f;
    auto& hunter = f.engine.hunter();
    hunter.activate(0);
    CHECK_FALSE(hunter.awaiting_portraits(0));
    f.tick(1);
    REQUIRE(f.calls() == 1);
    REQUIRE(f.call(0) == hunter.satiety_sequence());
    f.finish(ok_result());
    f.tick(1.1);
    CHECK_FALSE(hunter.awaiting_portraits(2.0));
    REQUIRE(hunter.awaiting_portraits(2.2));
    hunter.portraits = kAllAlive;
    f.tick(2.2);
    REQUIRE(hunter.portrait_baseline);
    CHECK_FALSE(hunter.checking_portraits);
    CHECK(f.calls() == 1);
}

TEST_CASE("portrait death includes exactly 80 percent but excludes 81 percent") {
    auto reading = kAllAlive;
    reading.brightness[0] = 80;
    reading.brightness[1] = 81;
    CHECK(dead_portraits(reading, kAllAlive) == std::vector<int>{0});
}

TEST_CASE("return to field waits for fresh coordinates and another second before requesting a portrait") {
    HuntFixture f;
    auto& hunter = f.engine.hunter();
    after_initial_feed(hunter);
    hunter.field_coordinates_after = 101;
    f.tick(10);
    CHECK_FALSE(hunter.awaiting_portraits(10));
    f.state.entities[0].seen = 102;
    f.publish_state();
    f.tick(11);
    CHECK_FALSE(hunter.awaiting_portraits(11.9));
    CHECK(hunter.awaiting_portraits(12));
    CHECK(f.calls() == 0);
}

TEST_CASE("leader death runs two left clicks and enter then resumes hunting") {
    HuntFixture f;
    auto& hunter = f.engine.hunter();
    after_initial_feed(hunter);
    hunter.portraits = portraits_of({false, true, true});
    f.tick(1);
    REQUIRE(f.calls() == 0);
    CHECK_FALSE(hunter.awaiting_portraits(1.2));
    REQUIRE(hunter.awaiting_portraits(1.3));
    hunter.portraits = portraits_of({false, true, true});
    f.tick(1.3);
    const auto expected = json::parse(R"([{"goto":{"x":1025,"y":625}},{"wait":500},{"click":2},{"wait":500},
                                          {"goto":{"x":1050,"y":625}},{"wait":500},{"click":2},{"wait":500},{"keyboard":"enter"}])");
    REQUIRE(f.call(0) == expected);
    f.finish(ok_result());
    f.tick(1.4);
    f.tick(1.5);
    CHECK(f.call(1).back() == json{{"click", 1}});
}

// (앱으로서 설명) 일반 캐릭터 초상화만 어두워지면 Enter 없이 포만감 시퀀스만 보낸다.
TEST_CASE("member death feeds and refreshes brightness after one second") {
    HuntFixture f;
    auto& hunter = f.engine.hunter();
    after_initial_feed(hunter);
    hunter.portraits = portraits_of({true, false, true});
    f.tick(1);
    REQUIRE(f.calls() == 0);
    CHECK_FALSE(hunter.awaiting_portraits(1.2));
    REQUIRE(hunter.awaiting_portraits(1.3));
    hunter.portraits = portraits_of({true, false, true});
    f.tick(1.3);
    CHECK(f.call(0) == hunter.satiety_sequence());
    f.finish(ok_result());
    f.tick(1.4);
    CHECK_FALSE(hunter.awaiting_portraits(2.3));
    REQUIRE(hunter.awaiting_portraits(2.5));
    hunter.portraits = kAllAlive;
    hunter.portraits->brightness.fill(120);
    f.tick(2.5);
    REQUIRE(hunter.portrait_baseline);
    CHECK(hunter.portrait_baseline->brightness[1] == 120);
    CHECK(f.calls() == 1);
}

TEST_CASE("healthy portraits end the check and continue clicking") {
    HuntFixture f;
    auto& hunter = f.engine.hunter();
    after_initial_feed(hunter);
    hunter.portraits = kAllAlive;
    f.tick(1);
    CHECK_FALSE(hunter.checking_portraits);
    REQUIRE(f.calls() == 1);
    CHECK(f.call(0).back() == json{{"click", 1}});
}

TEST_CASE("an isolated low HP reading does not run recovery") {
    HuntFixture f;
    auto& hunter = f.engine.hunter();
    after_initial_feed(hunter);
    hunter.portraits = portraits_of({true, false, true});
    f.tick(1);
    REQUIRE(f.calls() == 0);
    hunter.portraits = portraits_of({true, true, false});
    f.tick(1.3);
    CHECK_FALSE(hunter.checking_portraits);
    REQUIRE(f.calls() == 1);
    CHECK(f.call(0).back() == json{{"click", 1}});
}

TEST_CASE("activation schedules the initial feed again") {
    HuntFixture f;
    auto& hunter = f.engine.hunter();
    after_initial_feed(hunter);
    hunter.activate(0);
    CHECK_FALSE(hunter.initial_feed_done);
}

// (앱으로서 설명) 사냥 우클릭이 실행 중일 때 수동 시퀀스는 거부되지 않고, 우클릭만 취소한 뒤 그 결과가 오자마자 실행된다.
TEST_CASE("manual sequence preempts the running hunter click and runs right after its cancel result") {
    HuntFixture f;
    f.tick(1);
    REQUIRE(f.calls() == 1);
    const auto click = f.submits.last().id;
    f.engine.hunter().enabled = false;
    const json keys = json::array({json{{"keyboard", "e"}}});
    REQUIRE(f.command(msg::RunSequence{0, keys}).ok);
    CHECK(f.calls() == 1);
    REQUIRE_FALSE(f.cancels.empty());
    CHECK(f.cancels.last().id == click);
    f.finish(result(msg::SequenceStatus::Cancelled), click);
    REQUIRE(f.calls() == 2);
    CHECK(f.call(1) == keys);
    CHECK(f.submits.last().owner == msg::InputOwner::Manual);
}

// (앱으로서 설명) 앞 입력의 취소가 1초 넘게 걸리면 선점 입력은 늦게 실행하지 않고 버린다.
TEST_CASE("preempting input is dropped when the cancel takes longer than a second") {
    HuntFixture f;
    f.tick(1);
    const auto click = f.submits.last().id;
    f.engine.hunter().enabled = false;
    REQUIRE(f.command(msg::RunSequence{0, json::array({json{{"keyboard", "e"}}})}).ok);
    f.tick(2.5);
    f.finish(result(msg::SequenceStatus::Cancelled), click);
    CHECK(f.calls() == 1);
}

// (앱으로서 설명) 입력 설정에서 사냥 우클릭을 수동 실행보다 높이면, 우클릭 중 수동 실행은 선점하지 못하고 거절된다.
TEST_CASE("input priorities from settings decide whether a manual sequence can preempt the hunter") {
    HuntFixture f;
    f.engine.input_settings().priorities[common::InputKind::HunterClick] = 4;
    f.tick(1);
    REQUIRE(f.calls() == 1);
    f.engine.hunter().enabled = false;

    const auto reply = f.command(msg::RunSequence{0, json::array({json{{"keyboard", "e"}}})});

    CHECK(reply.error == "다른 시퀀스 실행 중입니다.");
    CHECK(f.cancels.empty());
}

TEST_CASE("simultaneous deaths prioritize leader recovery without toggling portraits") {
    HuntFixture f;
    auto& hunter = f.engine.hunter();
    after_initial_feed(hunter);
    for (double t : {1.0, 1.3}) {
        hunter.portraits = msg::PortraitReading{};
        hunter.portraits->brightness.fill(80);
        f.tick(t);
    }
    REQUIRE(f.calls() == 1);
    CHECK(f.call(0).back() == json{{"keyboard", "enter"}});
}
