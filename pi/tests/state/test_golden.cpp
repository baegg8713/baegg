// 상태 계층 차분 테스트: tests/golden/state.py 가 Python CharacterState 로 만든 기대값과 매 입력 뒤의 스냅숏을 비교한다.
#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <sstream>
#include <string>

#include "fixture.hpp"
#include "packet_json.hpp"

using namespace pi;
using namespace pi::state::test;
using msg::Json;

namespace {

template <class T>
Json opt(const std::optional<T>& value) {
    return value ? Json(*value) : Json(nullptr);
}

Json summarize(const msg::StateSnapshot& s, const msg::BattleEnded* end) {
    Json entities = Json::array();
    for (const auto& e : s.entities) {
        Json engagement = nullptr;
        if (e.engagement) engagement = Json::array({opt(e.engagement->actor), e.engagement->stamp, e.engagement->hold_s});
        entities.push_back(Json::array({e.id, opt(e.x), opt(e.y), e.seen, opt(e.moved_at), opt(e.type_code),
                                        opt(e.subtype), e.name, engagement, opt(e.wait_signal_at),
                                        opt(e.paired_signal_at)}));
    }
    Json gains = Json::array();
    for (auto [slot, gain] : s.last_gains) gains.push_back(Json::array({slot, gain}));
    Json j;
    j["phase"] = msg::phase_text(s.phase);
    j["blocked_reason"] = s.blocked_reason;
    j["session"] = opt(s.session);
    j["server_ip"] = s.server_ip;
    j["peer"] = s.peer.empty() ? Json(nullptr) : Json(s.peer);
    j["login_step"] = s.login_step;
    j["player"] = opt(s.player);
    j["map_name"] = s.map_name;
    j["combat"] = opt(s.combat);
    j["combat_epoch"] = s.combat_epoch;
    j["field_confirmed"] = s.field_confirmed;
    j["dead"] = s.dead;
    j["checking_whisper"] = s.checking_whisper;
    j["rejected"] = s.rejected;
    j["satiety"] = opt(s.satiety);
    j["ended_until"] = s.ended_until_mono;
    j["rejection_notice"] = s.rejection_notice_first
                                ? Json::array({*s.rejection_notice_first, *s.rejection_notice_second})
                                : Json(nullptr);
    j["rejection_notice_until"] = s.rejection_notice_until_mono;
    j["battle"] = s.battle;
    j["waiting_since"] = opt(s.waiting_since);
    j["battle_number"] = s.battle_number;
    j["battle_started_at"] = opt(s.battle_started_at);
    j["battle_entered"] = opt(s.battle_entered_mono);
    j["battle_target"] = s.battle_target
                             ? Json::array({s.battle_target->id, s.battle_target->type_code, s.battle_target->subtype})
                             : Json(nullptr);
    j["in_battle_cycle"] = s.in_battle_cycle;
    j["last_experience"] = opt(s.last_experience);
    j["last_gains"] = gains;
    j["entities"] = entities;
    j["end"] = end ? Json{{"source", end->source}, {"opcode", opt(end->opcode)}, {"field_entity", opt(end->field_entity)}}
                   : Json(nullptr);
    return j;
}

}  // namespace

TEST_CASE("state model matches the python character state on a random record stream", "[state][golden]") {
    std::ifstream in(std::string(PI_TEST_DATA) + "/state/golden.jsonl");
    REQUIRE(in.good());
    Fixture f;
    std::string line;
    int steps = 0;
    int ends = 0;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        const Json step = Json::parse(line);
        f.mono(step["mono"].get<double>());
        f.ended.clear();
        const std::string op = step["op"];
        if (op == "record") {
            f.bus.publish(packet_from_json(step["record"], f.capture));
        } else if (op == "flag") {
            const auto which = step["flag"] == "dead" ? msg::SetManualFlag::Flag::Dead
                                                      : msg::SetManualFlag::Flag::CheckingWhisper;
            f.bus.publish(msg::SetManualFlag{which, std::nullopt});
        } else {
            f.bus.publish(msg::AcknowledgeRejection{});
        }
        f.bus.dispatch();
        REQUIRE(f.ended.size() <= 1);
        ends += static_cast<int>(f.ended.size());
        const Json actual = summarize(f.snap(), f.ended.empty() ? nullptr : &f.ended.last());
        const Json& expected = step["expect"];
        if (actual != expected) {
            INFO("step " << steps << ": " << line.substr(0, 600));
            INFO("diff " << Json::diff(expected, actual).dump());
            REQUIRE(actual == expected);
        }
        steps++;
    }
    CHECK(steps >= 1000);
    CHECK(ends > 0);
}
