// 상태 계층 차분 테스트: tests/golden/state.py 가 Python CharacterState 로 만든 기대값과 매 입력 뒤의 스냅숏을 비교한다.
/*
 * [파일 개요] tests/state/test_golden.cpp
 * (앱으로서 설명) 상태 계층 전체를 Python CharacterState 와 비교하는 가장 넓은 테스트다. 무작위 레코드 2000줄 스트림을 넣으며
 *   매 입력 뒤 Phase·전투 번호·포만감·엔티티 표 등 스냅숏 전부가 Python 결과와 같은지 본다.
 * (개발지식을 위한 설명) 골든 jsonl 한 줄 = (시각, 동작, 기대 스냅숏). 무작위 입력으로 손으로 생각하지 못한 상태 조합까지 덮는
 *   "차분(differential) 테스트" 다. 처음 어긋난 지점에서 REQUIRE 로 멈추고 그 줄과 JSON 차이를 출력해 원인을 좁힌다.
 */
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

// (언어/문법 설명) 함수 템플릿: optional<T> 의 T 가 무엇이든(int, double 등) 같은 코드로 JSON(값 또는 null)으로 바꾼다.
template <class T>
Json opt(const std::optional<T>& value) {
    return value ? Json(*value) : Json(nullptr);
}

// (개발지식을 위한 설명) 스냅숏을 Python 기대값과 같은 모양의 JSON 으로 요약한다. 비교 대상 형식을 맞추는 어댑터다.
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
    // (언어/문법 설명) auto [slot, gain] 은 pair 를 값으로 복사해 받는 구조적 바인딩이다.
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

// (언어/문법 설명) TEST_CASE 의 두 번째 인자 "[state][golden]" 은 태그다. ./test_state "[golden]" 처럼 태그로 골라 실행할 수 있다.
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
        // (개발지식을 위한 설명) 단계마다 BattleEnded 기록을 비워, 이번 입력이 낸 종료 사건만 비교한다.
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
        // (개발지식을 위한 설명) 다를 때만 INFO 를 쌓고 REQUIRE 로 멈춘다. 같을 때는 2000번의 단언 출력 비용을 아낀다.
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
