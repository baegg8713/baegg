// 판단 계층 테스트가 함께 쓰는 도구입니다: 고정 난수·가짜 입력 통로·스냅숏·관측 만들기·JSON 근사 비교.
/*
 * [파일 개요] tests/decide/helpers.hpp
 * (앱으로서 설명) 판단 계층 테스트(test_engine, test_hunter, test_battle_camera, test_golden ...)가 함께 쓰는 재료다.
 *   - 상태 스냅숏 만들기(ready_state, entity, set_entity): "본캐가 (10,10)에 있고 전투모드가 켜진 필드" 같은 장면을 손으로 짠다.
 *   - 입력 시퀀스 모양(attack_at, retreat_open ...): 전투 중 판단 계층이 내야 하는 HID 시퀀스의 기대값이다.
 *   - 관측(obs, actor_at): 화면 판독(미니맵 점·체력바)이 만들어 냈을 결과를 직접 만든다.
 * (개발지식을 위한 설명) 테스트 대역(test double) 두 가지가 들어 있다.
 *   - Stub/Fake: FixedRandom(정해진 난수를 돌려줌), FakePort(제출을 기록만 함). 실제 객체 대신 인터페이스(Random, InputPort)를 구현한다.
 *   - 이것이 가능한 이유는 판단 계층이 난수·입력 통로를 인터페이스로 "주입"받기 때문이다(의존성 역전).
 *   또 Python 판(legacy)을 옮긴 코드라 많은 도구가 Python 테스트의 이름을 그대로 따른다(골든 비교 때 대응이 쉽게).
 * (언어/문법 설명) 헤더에 정의한 일반 함수는 inline 이어야 한다. 여러 .cpp 가 이 헤더를 include 해도 링크 때
 *   "같은 함수가 여러 번 정의됨"(ODR 위반) 오류가 나지 않게 하는 키워드다.
 */
#pragma once

#include <cmath>
#include <deque>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/screen_geometry.hpp"
#include "decide/battle_camera.hpp"
#include "decide/input_port.hpp"
#include "decide/random.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/state.hpp"

namespace pi::decide::test {

// (언어/문법 설명) using 선언: nlohmann::json 을 이 네임스페이스 안에서 json 으로 짧게 부른다.
using nlohmann::json;

// FixedRandom 은 미리 정한 값을 차례로 돌려주는 난수입니다. 값이 떨어지면 기본값을 쓴다.
// uniform_calls·random_calls 로 몇 번, 어떤 범위로 불렸는지 확인한다.
// (언어/문법 설명) public Random 상속 + override: 가상 함수를 재정의해, Random& 로 받는 엔진 코드가 이 구현을 부르게 한다(다형성).
class FixedRandom : public Random {
public:
    // (언어/문법 설명) std::deque 는 앞에서 꺼내고(pop_front) 뒤에 넣기가 빠른 큐다. 정해진 값을 차례로 돌려주는 데 쓴다.
    std::deque<double> uniforms;
    std::deque<double> randoms;
    double uniform_default = .75;
    double random_default = .0;
    std::vector<std::pair<double, double>> uniform_calls;
    int random_calls = 0;
    // expected 가 있으면 golden 이 기록한 호출 순서(['uniform', a, b, value] | ['random', value])를 그대로 따른다.
    std::optional<std::deque<json>> expected;
    std::vector<std::string> mismatches;

    double uniform(double a, double b) override {
        uniform_calls.push_back({a, b});
        if (expected) return next_expected("uniform", a, b);
        if (uniforms.empty()) return uniform_default;
        const double value = uniforms.front();
        uniforms.pop_front();
        return value;
    }
    double random() override {
        ++random_calls;
        if (expected) return next_expected("random", 0, 0);
        if (randoms.empty()) return random_default;
        const double value = randoms.front();
        randoms.pop_front();
        return value;
    }

private:
    // (개발지식을 위한 설명) 골든 재생 모드: Python 판이 실제로 부른 난수 순서를 그대로 재현하고, 순서·인자가 다르면 mismatches 에 쌓아 테스트가 보고한다.
    double next_expected(const char* kind, double a, double b) {
        if (expected->empty()) {
            mismatches.push_back(std::string("unexpected ") + kind);
            return 0;
        }
        const json draw = expected->front();
        expected->pop_front();
        if (draw[0] != kind) mismatches.push_back(std::string("kind ") + kind);
        if (draw[0] == "uniform") {
            if (draw[1].get<double>() != a || draw[2].get<double>() != b) mismatches.push_back("uniform args");
            return draw[3].get<double>();
        }
        return draw[1].get<double>();
    }
};

// FakePort 는 제출을 기록하는 입력 통로입니다(Python FakeHid).
// (앱으로서 설명) InputPort 는 Hunter(필드 자동 사냥)가 HID 로 시퀀스를 내보내는 통로다. 여기서는 실제로 보내지 않고 기록만 한다.
class FakePort : public InputPort {
public:
    struct Call {
        common::InputKind kind;
        json steps;
        bool jitter;
    };
    std::vector<Call> calls;
    int cancelled = 0;
    std::int64_t last_id = 0;

    std::int64_t submit(common::InputKind kind, const json& steps, bool jitter) override {
        calls.push_back({kind, steps, jitter});
        return ++last_id;
    }
    void cancel() override { ++cancelled; }
};

// result 는 SequenceResult 를 만듭니다.
// (언어/문법 설명) 기본 인자(= 0, = {})는 호출할 때 생략할 수 있다. std::move 는 복사 대신 문자열의 내부 버퍼를 옮긴다.
inline msg::SequenceResult result(msg::SequenceStatus status, int steps_completed = 0, std::string error = {}) {
    msg::SequenceResult out;
    out.status = status;
    out.steps_completed = steps_completed;
    out.error = std::move(error);
    return out;
}
inline msg::SequenceResult ok_result() { return result(msg::SequenceStatus::Completed); }
inline msg::SequenceResult failed_result(int steps_completed = 0) {
    return result(msg::SequenceStatus::Failed, steps_completed);
}

// status_of 는 Python 결과 문자열을 SequenceStatus 로 바꿉니다.
inline msg::SequenceStatus status_of(const std::string& text) {
    if (text == "completed") return msg::SequenceStatus::Completed;
    if (text == "failed") return msg::SequenceStatus::Failed;
    if (text == "cancelled") return msg::SequenceStatus::Cancelled;
    if (text == "busy") return msg::SequenceStatus::Busy;
    if (text == "cursor_unconfirmed") return msg::SequenceStatus::CursorUnconfirmed;
    throw std::invalid_argument(text);
}

// entity 는 엔티티 스냅숏을 만듭니다(Python Entity(x, y, seen, type_code, ...)).
inline msg::EntitySnapshot entity(std::uint16_t id, std::optional<int> x, std::optional<int> y, double seen = 100,
                                  std::optional<int> type = std::nullopt, std::optional<int> subtype = std::nullopt,
                                  std::optional<double> moved_at = std::nullopt) {
    msg::EntitySnapshot out;
    out.id = id;
    out.x = x;
    out.y = y;
    out.seen = seen;
    out.type_code = type;
    out.subtype = subtype;
    out.moved_at = moved_at;
    return out;
}

// compute_phase 는 Python CharacterState.phase 와 같은 우선순위로 단계를 계산해 스냅숏에 넣습니다.
// 상태 계층이 하던 계산을 테스트에서 다시 해, 손으로 만든 스냅숏이 실제 상태와 어긋나지 않게 한다.
// (개발지식을 위한 설명) 운영 코드(state 계층)의 우선순위 계산을 테스트가 한 번 더 구현한다. 상태 계층을 링크하지 않는 계층 규칙 때문이다(tests/decide 는 decide 만 링크).
inline void compute_phase(msg::StateSnapshot& s) {
    // (언어/문법 설명) 중첩 삼항 연산자 a ? b : c ? d : e 는 if-else if 사슬과 같다.
    s.blocked_reason = s.dead ? "본캐릭터 사망" : s.satiety == 0 ? "포만감 0" : s.rejected ? "전투 거부 패킷" : "";
    if (!s.capturing || s.connection_closed)
        s.phase = msg::Phase::Offline;
    else if (s.dead)
        s.phase = msg::Phase::FieldBlocked;
    else if (s.battle)
        s.phase = msg::Phase::Battle;
    else if (!s.blocked_reason.empty())
        s.phase = msg::Phase::FieldBlocked;
    else if (s.waiting_since)
        s.phase = msg::Phase::Waiting;
    else if (!s.field_confirmed)
        s.phase = msg::Phase::Unknown;
    else if (!s.combat)
        s.phase = msg::Phase::FieldUnconfirmed;
    else
        s.phase = *s.combat ? msg::Phase::FieldReady : msg::Phase::FieldBlocked;
}

// ready_state 는 Python 테스트의 ready() 와 같은 상태입니다(본캐 1 이 (10,10), 전투모드 켜짐, 포만감 2500).
// (앱으로서 설명) 사냥을 시작할 수 있는 "정상 필드" 상태다. 대부분의 테스트가 여기서 출발해 필요한 필드만 바꾼다.
inline msg::StateSnapshot ready_state() {
    msg::StateSnapshot s;
    s.capture_epoch = 1;
    s.capturing = true;
    s.session = 1;
    s.login_step = "현재 접속 중";
    s.player = 1;
    s.field_confirmed = true;
    s.combat = true;
    s.combat_epoch = 1;
    s.satiety = 2500;
    s.entities.push_back(entity(1, 10, 10, 100));
    compute_phase(s);
    return s;
}

// set_entity 는 같은 id 가 있으면 바꾸고 없으면 뒤에 붙입니다(Python dict 대입).
inline void set_entity(msg::StateSnapshot& s, const msg::EntitySnapshot& e) {
    for (auto& existing : s.entities)
        if (existing.id == e.id) {
            existing = e;
            return;
        }
    s.entities.push_back(e);
}

inline msg::EntitySnapshot* find_entity(msg::StateSnapshot& s, std::uint16_t id) {
    for (auto& existing : s.entities)
        if (existing.id == id) return &existing;
    return nullptr;
}

inline void remove_entity(msg::StateSnapshot& s, std::uint16_t id) {
    // (언어/문법 설명) std::erase_if(C++20)는 조건을 만족하는 원소를 컨테이너에서 지운다. [&] 람다는 바깥 변수(id)를 참조로 잡는다.
    std::erase_if(s.entities, [&](const auto& e) { return e.id == id; });
}

// P 는 점 하나를 짧게 쓰는 도구입니다.
inline msg::PointF P(double x, double y) { return {x, y}; }
// kScale 은 기본 미니맵 배율(설정 viewport_scale_x·y 의 기본값)이다.
inline const msg::PointF kScale{common::kDefaultViewportScaleX, common::kDefaultViewportScaleY};

// obs 는 Python 관측 튜플 (시각, 중심, {방향: 점들}) 을 만듭니다. 방향 0 은 Python None.
inline Observation obs(double stamp, std::optional<msg::PointF> center,
                       std::vector<std::pair<int, std::vector<msg::PointF>>> groups = {}) {
    Observation observation;
    observation.stamp = stamp;
    observation.center = center;
    observation.groups = std::move(groups);
    return observation;
}

// actor_at 은 기준점 (x,y) 위 126px 에 106×6 체력바 하나가 있는 장면입니다(Python actor_at).
// (앱으로서 설명) 전투 화면에서 아군/적 체력바 하나가 보이는 상황을 판독 결과 형태로 만든다. 조준 계산 테스트의 입력이다.
inline msg::BattleScene actor_at(int x = 640, int y = 360) {
    msg::BattleScene scene;
    scene.bars.push_back(msg::HealthBar{x - 53, y - 126, 106, 6, msg::PointF{double(x), double(y)}});
    return scene;
}

// attack_at 은 데스크톱 (x,y) 조준 뒤 기본 공격(+복귀) 시퀀스입니다(Python attack_at).
// (앱으로서 설명) 전투 공격 한 번: 조준점으로 커서 이동(goto) → 35ms → e 키(공격) → 2초 대기, 복귀가 있으면 3 키를 두 번.
inline json attack_at(int x = 960, int y = 540, bool returning = false) {
    // (언어/문법 설명) nlohmann::json 은 json::array({...})·json{{"키", 값}} 처럼 중괄호 초기화로 JSON 을 코드 안에 적을 수 있다.
    json out = json::array({json{{"goto", {{"x", x}, {"y", y}}}}, json{{"wait", 35}}, json{{"keyboard", "e"}},
                            json{{"wait", 2000}}});
    if (returning) {
        out.push_back(json{{"keyboard", "3"}});
        out.push_back(json{{"wait", 50}});
        out.push_back(json{{"keyboard", "3"}});
    }
    return out;
}

inline json retreat_open() { return json::array({json{{"keyboard", "esc"}}}); }
inline json retreat_click() {
    return json::array({json{{"goto", {{"x", 960}, {"y", 540}}}}, json{{"wait", 35}}, json{{"click", 2}}});
}
inline json retreat_confirm() { return json::array({json{{"keyboard", "enter"}}}); }

// non_wait 는 wait 를 뺀 단계만 남깁니다.
inline json non_wait(const json& steps) {
    json out = json::array();
    for (const auto& step : steps)
        if (!step.contains("wait")) out.push_back(step);
    return out;
}

// json_close 는 두 JSON 이 같은지 봅니다(숫자는 상대 1e-9 까지 같다고 본다). 다르면 why 에 경로를 남긴다.
/*
 * (개발지식을 위한 설명) 부동소수 비교는 == 대신 허용 오차로 한다. C++ 와 Python 은 계산 순서에 따라 마지막 자리가 다를 수 있어
 *   상대 오차 1e-9 이내면 같다고 본다. 다르면 "$.steps[3].x" 같은 경로를 남겨 실패 원인을 바로 찾게 한다.
 * (언어/문법 설명) 재귀 함수다: 배열·객체면 원소마다 자기 자신을 다시 부른다. why 는 출력용 포인터 인자(nullptr 이면 쓰지 않음).
 */
inline bool json_close(const json& a, const json& b, std::string* why = nullptr, const std::string& path = "$") {
    // (언어/문법 설명) [&] 캡처 람다를 지역 함수처럼 쓴다. 바깥의 why·path·a·b 를 그대로 쓴다.
    auto fail = [&](const std::string& text) {
        if (why) *why = path + ": " + text + " (" + a.dump() + " vs " + b.dump() + ")";
        return false;
    };
    if (a.is_number() && b.is_number()) {
        const double x = a.get<double>(), y = b.get<double>();
        if (x == y || std::fabs(x - y) <= 1e-9 * std::max({1.0, std::fabs(x), std::fabs(y)})) return true;
        return fail("number");
    }
    if (a.is_array() && b.is_array()) {
        if (a.size() != b.size()) return fail("size");
        for (std::size_t i = 0; i < a.size(); ++i)
            if (!json_close(a[i], b[i], why, path + "[" + std::to_string(i) + "]")) return false;
        return true;
    }
    if (a.is_object() && b.is_object()) {
        if (a.size() != b.size()) return fail("keys");
        for (auto it = a.begin(); it != a.end(); ++it) {
            if (!b.contains(it.key())) return fail("missing " + it.key());
            if (!json_close(it.value(), b.at(it.key()), why, path + "." + it.key())) return false;
        }
        return true;
    }
    if (a.type() != b.type()) return fail("type");
    return a == b ? true : fail("value");
}

// read_text 는 테스트 데이터 파일을 통째로 읽습니다.
// (언어/문법 설명) ifstream 의 rdbuf() 를 stringstream 에 흘려 넣는 것은 파일 전체를 문자열로 읽는 흔한 관용구다.
inline std::string read_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path);
    std::stringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

// satiety_file 은 pi/포만감.json 내용입니다(Python SATIETY_SEQUENCE).
// (개발지식을 위한 설명) PI_SOURCE_DIR 은 CMakeLists.txt 가 컴파일 정의(-D)로 넣는 소스 경로다. 실행 위치와 상관없이 파일을 찾게 한다.
inline json satiety_file() { return json::parse(read_text(std::string(PI_SOURCE_DIR) + "/포만감.json")); }

}  // namespace pi::decide::test
