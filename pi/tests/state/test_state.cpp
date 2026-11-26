// 상태 계층(StateModel) 단위 테스트. Python legacy/tests/test_pi_app.py StateTests, test_targeting.py 의 월드 부분,
// HuntTests·test_corner_calibration.py 가 기대는 상태 전이를 버스 입력(PacketEvent)으로 옮겼다.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "fixture.hpp"
#include "state/constants.hpp"

using namespace pi;
using namespace pi::state::test;
using msg::Phase;

namespace {

using Flag = msg::SetManualFlag::Flag;

std::pair<std::optional<int>, std::optional<int>> xy(const msg::EntitySnapshot* e) {
    REQUIRE(e != nullptr);
    return {e->x, e->y};
}

std::pair<std::optional<int>, std::optional<int>> at(int x, int y) { return {x, y}; }

}  // namespace

// ---------------------------------------------------------------- StateTests

TEST_CASE("client battle rejection notice shows the two values for five seconds", "[state]") {
    Fixture f;
    f.ready();
    const std::pair<std::uint32_t, std::uint32_t> values[] = {{4, 0}, {1, 3}, {2, 2}, {256, 65537}};
    double now = 100;
    for (auto [first, second] : values) {
        f.mono(now);
        f.c2s(msg::BattleRejectionNoticeCandidate{first, second}, 100, 2);
        CHECK(f.snap().rejection_notice_first == first);
        CHECK(f.snap().rejection_notice_second == second);
        CHECK(f.snap().rejection_notice_until_mono == now + 5);
        CHECK(f.phase() == Phase::FieldReady);
        REQUIRE(!f.notices.empty());
        CHECK(f.notices.last().first == first);
        CHECK(f.notices.last().second == second);
        now += 1;
    }
    CHECK(f.notices.size() == 4);
    // 마지막 신호(103) + 5 초 = 108 에는 표시가 끝난다(Python: monotonic() < until).
    CHECK_FALSE(108 < f.snap().rejection_notice_until_mono);
}

TEST_CASE("rejection notice outside client port 8000 is not shown", "[state]") {
    Fixture f;
    f.ready();
    f.send(msg::BattleRejectionNoticeCandidate{4, 0},
           PacketOptions{.direction = msg::Direction::C2S, .port = 4011});
    f.send(msg::BattleRejectionNoticeCandidate{4, 0}, PacketOptions{.direction = msg::Direction::S2C});
    CHECK_FALSE(f.snap().rejection_notice_first.has_value());
    CHECK(f.notices.empty());
}

TEST_CASE("field without satiety or combat mode is battle ready and only whisper or combat off change it", "[state]") {
    Fixture f;
    f.s2c(msg::PlayerIdCandidate{1});
    f.s2c(moves({ref(1, 10, 10)}));
    CHECK(f.phase() == Phase::FieldUnconfirmed);
    CHECK_FALSE(f.snap().satiety.has_value());
    f.flag(Flag::CheckingWhisper, true);
    CHECK(f.snap().checking_whisper);
    CHECK(f.phase() == Phase::FieldUnconfirmed);
    f.flag(Flag::CheckingWhisper, false);
    CHECK_FALSE(f.snap().checking_whisper);
    f.s2c(msg::CombatMode{1, false});
    CHECK(f.phase() == Phase::FieldBlocked);
    CHECK(f.snap().blocked_reason.empty());
}

TEST_CASE("display cycle goes through request rejection entry end and satiety zero", "[state]") {
    Fixture f;
    f.ready();
    f.mono(500);
    f.c2s(msg::BattleStartRequestCandidate{});
    CHECK(f.phase() == Phase::Waiting);
    f.s2c(msg::BattleRejectionResponse{14});
    CHECK(f.phase() == Phase::FieldBlocked);
    CHECK(f.snap().blocked_reason == "전투 거부 패킷");
    REQUIRE(f.rejected.size() == 1);
    CHECK(f.rejected.last().code == 14);
    f.s2c(msg::CombatMode{1, true});
    CHECK(f.phase() == Phase::FieldReady);
    f.c2s(msg::BattleStartRequestCandidate{});
    f.s2c(msg::BattleEntryCandidate{4, {}});
    CHECK(f.phase() == Phase::Battle);
    CHECK(f.snap().battle_number == 1);
    f.s2c(msg::BattleEndCandidate{});
    CHECK(f.phase() == Phase::FieldReady);
    CHECK(f.snap().ended_until_mono == 501);
    REQUIRE(f.ended.size() == 1);
    CHECK(f.ended.last().source == "battle_end_candidate");
    f.s2c(msg::SatietyCandidate{0});
    CHECK(f.phase() == Phase::FieldBlocked);
    CHECK(f.snap().blocked_reason == "포만감 0");
}

TEST_CASE("login steps and manual observations are reflected", "[state]") {
    Fixture f;
    f.s2c(msg::SecondaryLoginScreenCandidate{});
    CHECK(f.phase() == Phase::Unknown);
    CHECK(f.snap().login_step == "2차 로그인 화면");
    f.s2c(msg::CharacterSelectionCandidate{});
    CHECK(f.snap().login_step == "캐릭터 선택 화면");

    Fixture g;
    g.ready();
    g.flag(Flag::CheckingWhisper, std::nullopt);
    CHECK(g.snap().checking_whisper);
    CHECK(g.phase() == Phase::FieldReady);
    g.flag(Flag::Dead, std::nullopt);
    CHECK(g.phase() == Phase::FieldBlocked);
    CHECK(g.snap().blocked_reason == "본캐릭터 사망");
}

TEST_CASE("other entity combat mode is ignored and only own mode or connection close change phase", "[state]") {
    Fixture f;
    f.ready();
    CHECK(f.phase() == Phase::FieldReady);
    f.s2c(msg::CombatMode{2, false});
    CHECK(f.phase() == Phase::FieldReady);
    f.s2c(msg::CombatMode{1, false});
    CHECK(f.phase() == Phase::FieldBlocked);
    // 다른 연결의 FIN/RST 는 무시한다.
    f.bus.publish(msg::ConnectionClosed{f.capture, "server", 8000, "client", 50001});
    f.bus.dispatch();
    CHECK(f.phase() == Phase::FieldBlocked);
    // 이전 캡처의 늦은 알림도 무시한다.
    f.bus.publish(msg::ConnectionClosed{f.capture + 1, "server", 8000, "client", 50000});
    f.bus.dispatch();
    CHECK_FALSE(f.snap().connection_closed);
    f.bus.publish(msg::ConnectionClosed{f.capture, "server", 8000, "client", 50000});
    f.bus.dispatch();
    CHECK(f.snap().connection_closed);
    CHECK(f.phase() == Phase::Offline);
    CHECK(f.snap().cause.source == msg::StateCause::Source::Connection);
}

TEST_CASE("battle end immediately returns to field and keeps the field position", "[state]") {
    Fixture f;
    f.ready();
    f.s2c(msg::BattleWaitSignalCandidate{1});
    CHECK(f.phase() == Phase::Waiting);
    f.s2c(msg::BattleEntryCandidate{4, {}});
    CHECK(f.phase() == Phase::Battle);
    f.s2c(msg::BattleEndCandidate{});
    CHECK(f.phase() == Phase::FieldReady);
    CHECK(xy(f.entity(1)) == at(10, 10));
    f.s2c(moves({ref(1, 12, 10)}), 101);
    CHECK(f.phase() == Phase::FieldReady);
}

TEST_CASE("battle entry timer uses capture time and duplicate entry does not reset it", "[state]") {
    Fixture f;
    f.ready();
    f.send(msg::BattleEntryCandidate{4, {}}, PacketOptions{.captured_mono = 143.9});
    f.send(msg::BattleEntryCandidate{4, {}}, PacketOptions{.captured_mono = 146.1});
    CHECK(f.snap().battle_entered_mono == 143.9);
    CHECK(f.snap().battle_number == 1);
    f.s2c(msg::BattleEndCandidate{});
    CHECK_FALSE(f.snap().battle_entered_mono.has_value());
}

TEST_CASE("each end signal returns to field without a next position packet", "[state]") {
    for (int which = 0; which < 3; ++which) {
        DYNAMIC_SECTION("end kind " << which) {
            Fixture f;
            f.ready();
            f.s2c(msg::BattleEntryCandidate{4, {}});
            // 전투 공간의 좌표가 저장해 둔 필드 위치를 덮어쓰면 안 된다.
            f.s2c(moves({ref(1, 1, 2)}), 101);
            msg::Decoded end = which == 0   ? msg::Decoded{msg::BattleEndCandidate{}}
                               : which == 1 ? msg::Decoded{msg::BattleEndNoticeCandidate{}}
                                            : msg::Decoded{msg::BattleResultSnapshotCandidate{}};
            f.s2c(end, 102);
            CHECK(f.phase() == Phase::FieldReady);
            CHECK(xy(f.entity(1)) == at(10, 10));
            f.s2c(msg::EntityDetailCandidate{ref(0x8001, 11, 10, 0x44)}, 102);
            f.s2c(msg::BattleResultSnapshotCandidate{}, 103);
            CHECK(f.entity(0x8001) != nullptr);
        }
    }
}

TEST_CASE("field monster movement ends battle without experience packet", "[state]") {
    Fixture f;
    f.ready();
    f.mono(300);
    f.s2c(msg::BattleEntryCandidate{4, {}}, 101);
    const auto movement = ref(0x8001, 14, 20);
    f.s2c(moves({movement}), 101);
    f.s2c(moves({ref(1, 1, 2)}), 101.5);
    CHECK(f.phase() == Phase::Battle);
    CHECK(f.ended.empty());
    f.s2c(moves({movement}), 102);
    REQUIRE(f.ended.size() == 1);
    CHECK(f.ended.last().field_entity == std::optional<std::uint16_t>(0x8001));
    CHECK(f.ended.last().source == "entity_position_updates");
    CHECK(f.ended.last().packet_time == 102);
    CHECK(f.ended.last().battle_number == 1);
    CHECK(f.phase() == Phase::FieldReady);
    CHECK(f.snap().ended_until_mono == 301);
    CHECK(xy(f.entity(1)) == at(10, 10));
    CHECK(xy(f.entity(0x8001)) == at(14, 20));
    f.s2c(msg::BattleEndCandidate{}, 103);
    CHECK(f.entity(0x8001) != nullptr);
}

TEST_CASE("field monster container is applied after inferred end", "[state]") {
    Fixture f;
    f.ready();
    f.s2c(msg::BattleEntryCandidate{4, {}}, 101);
    f.s2c(msg::EntityContainerCandidate{{ref(0x8009, 17, 20, 0x44)}, {}}, 102);
    REQUIRE(f.ended.size() == 1);
    CHECK(f.ended.last().field_entity == std::optional<std::uint16_t>(0x8009));
    REQUIRE(f.entity(0x8009) != nullptr);
    CHECK(f.entity(0x8009)->type_code == 0x44);
}

TEST_CASE("end without known player still reports general field", "[state]") {
    Fixture f;
    f.s2c(msg::BattleEndCandidate{});
    CHECK(f.phase() == Phase::FieldUnconfirmed);
}

TEST_CASE("map transition and reconnect invalidate permissions", "[state]") {
    Fixture f;
    f.ready();
    f.s2c(msg::MapTransitionCandidate{});
    CHECK(f.phase() == Phase::Unknown);
    f.s2c(msg::PlayerIdCandidate{8}, 100, 2);
    CHECK_FALSE(f.snap().combat.has_value());
    CHECK_FALSE(f.snap().field_confirmed);
    CHECK(f.snap().session == 2);
    CHECK(f.snap().player == 8);
}

// ---------------------------------------------------------------- 월드(test_targeting.py 의 GameState 부분)

namespace {

void world_setup(Fixture& f) {
    f.s2c(msg::PlayerIdCandidate{1});
    f.s2c(moves({ref(1, 10, 10)}), 100);
    f.s2c(msg::EntityDetailCandidate{ref(0x8001, 12, 10, 0x44)}, 100);
}

void move_monster(Fixture& f, double stamp = 100.1) { f.s2c(moves({ref(0x8001, 13, 10)}), stamp); }

}  // namespace

TEST_CASE("first sighting and unchanged refresh are not movement", "[state][world]") {
    Fixture f;
    world_setup(f);
    CHECK_FALSE(f.entity(0x8001)->moved_at.has_value());
    f.s2c(moves({ref(0x8001, 12, 10)}), 100.2);
    CHECK_FALSE(f.entity(0x8001)->moved_at.has_value());
    move_monster(f, 100.3);
    f.s2c(moves({ref(0x8001, 13, 10)}), 100.9);
    CHECK(f.entity(0x8001)->moved_at == 100.3);
    CHECK(f.entity(0x8001)->seen == 100.9);
}

TEST_CASE("stale position packets do not overwrite coordinates or movement time", "[state][world]") {
    Fixture f;
    world_setup(f);
    move_monster(f);
    f.s2c(moves({ref(0x8001, 20, 20)}), 99);
    CHECK(xy(f.entity(0x8001)) == at(13, 10));
    CHECK(f.entity(0x8001)->moved_at == 100.1);
}

TEST_CASE("direct wait signal records a two second engagement that movement within hold keeps", "[state][world]") {
    Fixture f;
    world_setup(f);
    move_monster(f);
    f.s2c(msg::BattleWaitSignalCandidate{0x8001}, 100.2);
    auto* m = f.entity(0x8001);
    REQUIRE(m->engagement.has_value());
    CHECK_FALSE(m->engagement->actor.has_value());
    CHECK(m->engagement->stamp == 100.2);
    CHECK(m->engagement->hold_s == 2);
    CHECK(m->wait_signal_at == 100.2);
    f.s2c(moves({ref(0x8001, 14, 10)}), 100.4);
    CHECK(f.entity(0x8001)->engagement.has_value());
}

TEST_CASE("other player pair stays engaged until movement after the hold", "[state][world]") {
    Fixture f;
    world_setup(f);
    move_monster(f);
    f.s2c(msg::EntityDetailCandidate{ref(2, 11, 11, 0x42)}, 100);
    f.s2c(msg::EntityIdCandidate{0x10002, 2}, 100.2);
    f.s2c(msg::EntityIdCandidate{0x18001, 0x8001}, 100.21);
    auto* m = f.entity(0x8001);
    REQUIRE(m->engagement.has_value());
    CHECK(m->engagement->actor == std::optional<std::uint16_t>(2));
    CHECK(m->engagement->hold_s == 11);
    CHECK(m->paired_signal_at == 100.21);
    f.s2c(moves({ref(0x8001, 14, 10)}), 110);
    CHECK(f.entity(0x8001)->engagement.has_value());
    f.s2c(moves({ref(0x8001, 14, 10)}), 112);
    CHECK(f.entity(0x8001)->engagement.has_value());  // 같은 좌표 재수신은 이동이 아니다
    f.s2c(moves({ref(0x8001, 15, 10)}), 112.1);
    CHECK_FALSE(f.entity(0x8001)->engagement.has_value());
    // 연속 신호 시각은 교전과 별개로 남는다(판단 계층이 11초 창으로 본다).
    CHECK(f.entity(0x8001)->paired_signal_at == 100.21);
}

TEST_CASE("pair outside twenty milliseconds is not an engagement", "[state][world]") {
    Fixture f;
    world_setup(f);
    f.s2c(msg::EntityIdCandidate{0x10002, 2}, 100.2);
    f.s2c(msg::EntityIdCandidate{0x18001, 0x8001}, 100.23);
    CHECK_FALSE(f.entity(0x8001)->engagement.has_value());
    CHECK_FALSE(f.entity(0x8001)->paired_signal_at.has_value());
}

TEST_CASE("entity update and map transition clear motion and engagement", "[state][world]") {
    Fixture f;
    world_setup(f);
    move_monster(f);
    f.s2c(msg::BattleWaitSignalCandidate{0x8001}, 100.2);
    f.s2c(msg::EntityUpdateCandidate{0x8001}, 100.3);
    auto* m = f.entity(0x8001);
    CHECK_FALSE(m->engagement.has_value());
    CHECK_FALSE(m->wait_signal_at.has_value());
    CHECK_FALSE(m->moved_at.has_value());
    CHECK_FALSE(m->x.has_value());
    CHECK_FALSE(m->type_code.has_value());  // 몬스터 ID 는 다른 하위 유형에 재사용될 수 있다
    f.s2c(moves({ref(0x8001, 14, 10)}), 101);
    CHECK_FALSE(f.entity(0x8001)->moved_at.has_value());
    f.s2c(msg::BattleWaitSignalCandidate{0x8001}, 101.5);
    f.s2c(msg::MapTransitionCandidate{}, 102);
    CHECK(f.snap().entities.empty());
}

TEST_CASE("field type memory expires after thirty seconds and cannot cross map transition", "[state][world]") {
    Fixture f;
    world_setup(f);
    f.s2c(msg::EntityDetailCandidate{ref(0x8001, 12, 10, 0x48, 3)}, 100);
    // 전투 한 주기로 엔티티를 비운다(기억은 남는다).
    f.s2c(msg::BattleEntryCandidate{4, {}}, 100.5);
    f.s2c(msg::BattleEndCandidate{}, 101);
    CHECK(f.entity(0x8001) == nullptr);
    f.s2c(moves({ref(0x8001, 12, 10)}), 131);
    CHECK_FALSE(f.entity(0x8001)->type_code.has_value());
    f.s2c(msg::EntityDetailCandidate{ref(0x8001, 12, 10, 0x48, 3)}, 132);
    f.s2c(msg::MapTransitionCandidate{}, 133);
    f.s2c(moves({ref(0x8001, 15, 10)}), 134);
    CHECK_FALSE(f.entity(0x8001)->type_code.has_value());
}

TEST_CASE("position only return within thirty seconds restores the verified type", "[state][world]") {
    Fixture f;
    world_setup(f);
    f.s2c(msg::EntityDetailCandidate{ref(0x8001, 12, 10, 0x48, 3)}, 100);
    f.s2c(msg::BattleEntryCandidate{4, {}}, 100.5);
    f.s2c(msg::BattleEndCandidate{}, 101);
    f.s2c(moves({ref(0x8001, 12, 10)}), 130);
    CHECK(f.entity(0x8001)->type_code == 0x48);
    CHECK(f.entity(0x8001)->subtype == 3);
}

// ---------------------------------------------------------------- HuntTests 가 기대는 상태 전이

TEST_CASE("first end result repopulates matching compact monsters of the own map group", "[state][world]") {
    Fixture f;
    f.ready();
    const std::uint32_t matching = 0xA13A, different = 0xB093;
    f.s2c(msg::BattleEntryCandidate{4, {}}, 101);
    msg::BattleResultSnapshotCandidate result;
    result.embedded_entities = {ref(0x13D0001, 10, 10, 0x42, 14)};
    result.compact_entities = {ref(0x13D0000 | different, 10, 10, 0x49, 0x84),
                               ref(0x13D0000 | matching, 14, 10, 0x49, 0x8A),
                               ref(0x14D0000 | 0xC000, 14, 10, 0x49, 0x8A)};  // 다른 맵 묶음은 반영하지 않는다
    f.s2c(result, 102);
    REQUIRE(f.entity(matching) != nullptr);
    CHECK(f.entity(matching)->subtype == 0x8A);
    CHECK(f.entity(0xC000) == nullptr);
    CHECK(xy(f.entity(1)) == at(10, 10));
    f.s2c(moves({ref(matching, 15, 10), ref(different, 11, 10)}), 103);
    CHECK(f.entity(matching)->moved_at == 103);
    CHECK(f.phase() == Phase::FieldReady);
}

TEST_CASE("position only return recovers verified field type without reusing coordinates", "[state][world]") {
    Fixture f;
    f.ready();
    const std::uint16_t matching = 0x9BE0, replaced = 0x9DCA;
    for (auto ident : {matching, replaced}) f.s2c(msg::EntityDetailCandidate{ref(ident, 13, 10, 0x48, 3)});
    f.s2c(msg::BattleEntryCandidate{4, {}}, 101);
    f.s2c(msg::EntityUpdateCandidate{replaced}, 102);
    f.s2c(msg::BattleEndCandidate{}, 103);
    CHECK(f.entity(matching) == nullptr);
    f.s2c(moves({ref(matching, 13, 10), ref(replaced, 11, 10)}), 104);
    f.s2c(moves({ref(matching, 14, 10), ref(replaced, 12, 10)}), 105);
    CHECK(f.entity(matching)->subtype == 3);
    CHECK(f.entity(matching)->moved_at == 105);
    CHECK_FALSE(f.entity(replaced)->type_code.has_value());
}

TEST_CASE("manual battle confirms the target paired with the own character only", "[state][world]") {
    Fixture f;
    f.ready();
    const std::uint16_t new_target = 0x9BE0, other_target = 0x9DCA, same_type = 0xB220;
    for (auto [ident, subtype] : std::initializer_list<std::pair<std::uint16_t, int>>{
             {new_target, 110}, {other_target, 3}, {same_type, 110}})
        f.s2c(msg::EntityDetailCandidate{ref(ident, 13, 10, 0x48, subtype)}, 101);
    for (auto [stamp, player, ident] : std::initializer_list<std::tuple<double, std::uint16_t, std::uint16_t>>{
             {102.0, 1, new_target}, {103.0, 5, other_target}}) {
        f.s2c(msg::EntityIdCandidate{0x10000u | player, player}, stamp);
        f.s2c(msg::EntityIdCandidate{0x10000u | ident, ident}, stamp + .005);
    }
    f.s2c(msg::BattleEntryCandidate{4, {}}, 106.5);
    REQUIRE(f.snap().battle_target.has_value());
    CHECK(f.snap().battle_target->id == new_target);
    CHECK(f.snap().battle_target->type_code == 0x48);
    CHECK(f.snap().battle_target->subtype == 110);
}

TEST_CASE("two own pairs leave the battle target unconfirmed", "[state][world]") {
    Fixture f;
    f.ready();
    for (std::uint16_t ident : {0x9BE0, 0x9BE1}) f.s2c(msg::EntityDetailCandidate{ref(ident, 13, 10, 0x48, 1)}, 101);
    f.s2c(msg::EntityIdCandidate{0x10001, 1}, 102);
    f.s2c(msg::EntityIdCandidate{0x19BE0, 0x9BE0}, 102.005);
    f.s2c(msg::EntityIdCandidate{0x10001, 1}, 103);
    f.s2c(msg::EntityIdCandidate{0x19BE1, 0x9BE1}, 103.005);
    f.s2c(msg::BattleEntryCandidate{4, {}}, 104);
    CHECK_FALSE(f.snap().battle_target.has_value());
}

// ---------------------------------------------------------------- 좌상단 보정(test_corner_calibration.py)이 기대는 상태

TEST_CASE("client movement packets produce a snapshot whose cause names the destination", "[state][corner]") {
    Fixture f;
    f.ready();
    f.changes.clear();
    f.send(msg::ClientMovementCandidate{}, PacketOptions{.stamp = 100.1, .direction = msg::Direction::C2S});
    REQUIRE(f.changes.size() == 1);
    const auto& cause = f.changes.last().snapshot->cause;
    CHECK(cause.source == msg::StateCause::Source::Packet);
    CHECK(cause.direction == msg::Direction::C2S);
    CHECK(cause.kind == "client_movement_candidate");
    CHECK(cause.dst == "server");
    CHECK(cause.unix_s == 100.1);
    CHECK(f.snap().server_ip == "server");
}

TEST_CASE("own position updates set seen to the packet time and other entities do not", "[state][corner]") {
    Fixture f;
    f.ready();
    f.s2c(moves({ref(2, 85, 95)}), 101);
    CHECK(f.snap().own()->seen == 100);
    f.s2c(moves({ref(1, 85, 95)}), 102);
    CHECK(f.snap().own()->seen == 102);
    CHECK(xy(f.snap().own()) == at(85, 95));
    CHECK(f.changes.last().snapshot->cause.kind == "entity_position_updates");
}

TEST_CASE("map transition character selection and player id are announced before the state changes", "[state][corner]") {
    Fixture f;
    f.ready();
    std::vector<std::string> order;
    f.bus.subscribe<msg::CharacterOrMapChanged>([&](const msg::CharacterOrMapChanged& m) { order.push_back("changed:" + m.kind); });
    f.bus.subscribe<msg::StateChanged>([&](const msg::StateChanged& m) { order.push_back("state:" + m.snapshot->cause.kind); });
    f.s2c(msg::MapTransitionCandidate{});
    f.s2c(msg::CharacterSelectionCandidate{});
    f.s2c(msg::PlayerIdCandidate{1});
    f.c2s(msg::ClientMovementCandidate{});
    CHECK(order == std::vector<std::string>{
                       "changed:map_transition_candidate", "state:map_transition_candidate",
                       "changed:character_selection_candidate", "state:character_selection_candidate",
                       "changed:player_id_candidate", "state:player_id_candidate", "state:client_movement_candidate"});
}

TEST_CASE("battle start is visible to the corner record through the snapshot", "[state][corner]") {
    Fixture f;
    f.ready();
    f.s2c(msg::BattleWaitSignalCandidate{1}, 110);
    CHECK(f.snap().waiting_since == 110);
    f.s2c(msg::BattleEntryCandidate{4, {}}, 111);
    CHECK(f.snap().battle);
}

// ---------------------------------------------------------------- 버스 규칙

TEST_CASE("events are published before the state change of the same packet", "[state][bus]") {
    Fixture f;
    f.ready();
    std::vector<std::string> order;
    f.bus.subscribe<msg::BattleEnded>([&](const msg::BattleEnded&) { order.push_back("ended"); });
    f.bus.subscribe<msg::BattleRejected>([&](const msg::BattleRejected&) { order.push_back("rejected"); });
    f.bus.subscribe<msg::StateChanged>([&](const msg::StateChanged&) { order.push_back("state"); });
    f.s2c(msg::BattleEntryCandidate{4, {}}, 101);
    f.s2c(msg::BattleEndCandidate{}, 102);
    f.s2c(msg::BattleRejectionResponse{14}, 103);
    CHECK(order == std::vector<std::string>{"state", "ended", "state", "rejected", "state"});
}

TEST_CASE("rejection from another session is not announced", "[state][bus]") {
    Fixture f;
    f.ready();
    f.s2c(msg::BattleRejectionResponse{14}, 100, 9);
    CHECK(f.rejected.empty());
    CHECK_FALSE(f.snap().rejected);
}

TEST_CASE("acknowledge rejection clears the rejected flag", "[state][bus]") {
    Fixture f;
    f.ready();
    f.s2c(msg::BattleRejectionResponse{14});
    CHECK(f.phase() == Phase::FieldBlocked);
    f.bus.publish(msg::AcknowledgeRejection{});
    f.bus.dispatch();
    CHECK_FALSE(f.snap().rejected);
    CHECK(f.phase() == Phase::FieldReady);
    CHECK(f.snap().cause.source == msg::StateCause::Source::Command);
}

TEST_CASE("capture restart resets the state and raises the capture epoch", "[state][bus]") {
    Fixture f;
    f.ready();
    const auto epoch = f.snap().capture_epoch;
    const auto version = f.snap().version;
    f.capture = 8;
    f.start();
    CHECK(f.snap().capture_epoch == epoch + 1);
    CHECK(f.snap().version == version + 1);
    CHECK(f.snap().capturing);
    CHECK_FALSE(f.snap().player.has_value());
    CHECK(f.snap().entities.empty());
    CHECK(f.phase() == Phase::Unknown);
}

TEST_CASE("packets of an earlier capture or after capture end are ignored", "[state][bus]") {
    Fixture f;
    f.ready();
    auto stale = f.event(msg::PlayerIdCandidate{5});
    stale.meta.capture = f.capture - 1;
    const auto version = f.snap().version;
    f.bus.publish(stale);
    f.bus.dispatch();
    CHECK(f.snap().version == version);
    CHECK(f.snap().player == 1);
    f.bus.publish(msg::CaptureEnded{f.capture - 1, ""});
    f.bus.dispatch();
    CHECK(f.snap().capturing);
    f.bus.publish(msg::CaptureEnded{f.capture, ""});
    f.bus.dispatch();
    CHECK_FALSE(f.snap().capturing);
    CHECK(f.phase() == Phase::Offline);
    f.s2c(msg::PlayerIdCandidate{5});
    CHECK(f.snap().player == 1);
}

TEST_CASE("packet events queued behind the capture end are applied before the capture goes offline", "[state][bus]") {
    Fixture f;
    f.ready();
    // 해석 계층이 CaptureEnded 보다 먼저 받은 패킷의 사건은 버스 한 바퀴 늦게 CaptureEnded 뒤에 들어온다.
    f.bus.publish(msg::CaptureEnded{f.capture, ""});
    f.bus.publish(f.event(msg::PlayerIdCandidate{5}));
    f.bus.dispatch();
    CHECK(f.snap().player == 5);
    CHECK_FALSE(f.snap().capturing);
    CHECK(f.phase() == Phase::Offline);
}

TEST_CASE("entities keep first seen order and battle end restores the own entity first", "[state][bus]") {
    Fixture f;
    f.ready();
    f.s2c(moves({ref(0x8003, 1, 1), ref(0x8001, 2, 2)}), 100);
    f.s2c(msg::EntityNameOrMetadata{2, "이름", std::nullopt}, 100);
    std::vector<std::uint16_t> ids;
    for (const auto& e : f.snap().entities) ids.push_back(e.id);
    CHECK(ids == std::vector<std::uint16_t>{1, 0x8003, 0x8001, 2});
    CHECK(f.entity(2)->name == "이름");
    f.s2c(msg::BattleWaitSignalCandidate{1}, 101);
    f.s2c(msg::BattleEntryCandidate{4, {}}, 102);
    f.s2c(moves({ref(0x0005, 3, 3)}), 102.5);
    f.s2c(msg::BattleEndCandidate{}, 103);
    ids.clear();
    for (const auto& e : f.snap().entities) ids.push_back(e.id);
    CHECK(ids == std::vector<std::uint16_t>{1});
}

TEST_CASE("monster type candidates match the python constant", "[state]") {
    CHECK(state::MONSTER_TYPE_CANDIDATES == std::array<int, 5>{0x44, 0x48, 0x49, 0x4A, 0x4D});
    CHECK(state::is_monster_type(0x4A));
    CHECK_FALSE(state::is_monster_type(0x42));
    CHECK_FALSE(state::is_monster_type(std::nullopt));
}
