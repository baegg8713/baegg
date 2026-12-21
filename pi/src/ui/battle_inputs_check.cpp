/*
 * [파일 개요] ui/battle_inputs_check.cpp
 * (앱으로서 설명) 전투 입력 설정 JSON 의 모양: {"start": [...], "targets": [{attack, return, lead_px, pan_ms} x3],
 *   "retreat": {open, click, confirm}, "retreat_gap_ms": 정수}. 이 파일은 그 구조를 하나씩 확인하고, 각 시퀀스를
 *   common::validate_sequence(HID 실행기와 같은 검사기)에 넣어 본다.
 * (개발지식을 위한 설명) 실패는 예외로 알린다. 호출자(UiModel)가 잡아 e.what() 문구를 오류 창에 띄운다.
 */
#include "ui/battle_inputs_check.hpp"

#include <array>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

#include "common/battle_color.hpp"
#include "common/sequence.hpp"

namespace pi::ui {

namespace {

using Json = nlohmann::json;  // (언어/문법 설명) 긴 타입 이름의 별칭. 이름 없는 네임스페이스 안이라 이 파일에서만 유효.

// goto_step 은 좌표 이동 단계 {"goto": {"x", "y"}} 를 만듭니다.
// (언어/문법 설명) nlohmann::json 은 중첩 중괄호로 객체를 만든다: {{"키", 값}, ...} 이 {"키": 값, ...} 이 된다.
Json goto_step(int x, int y) {
    return Json{{"goto", {{"x", x}, {"y", y}}}};
}

// has_wait 은 단계가 wait 키를 가진 객체인지입니다(Python 'wait' in step).
bool has_wait(const Json& step) {
    return step.is_object() && step.contains("wait");
}

// at_aim 은 조준점으로 이동하는 단계를 공격 시퀀스 앞에 붙입니다(Python battle_inputs.at_aim).
// 공격 시퀀스가 wait 로 시작하지 않으면 뗌 간격(35ms)을 사이에 넣는다.
// (앱으로서 설명) 실제 전투에서 공격은 '적 부대 발밑으로 커서 이동(goto) → 공격 단계'로 실행된다. 여기선 화면 중앙(960,540)을 조준점 대표값으로 쓴다.
Json at_aim(const Json& steps, int x, int y) {
    Json out = Json::array({goto_step(x, y)});
    if (!(steps.is_array() && !steps.empty() && has_wait(steps[0])))
        out.push_back(Json{{"wait", common::kReleaseGapMs}});
    if (steps.is_array())
        for (const auto& step : steps) out.push_back(step);
    return out;
}

// join_steps 는 두 시퀀스를 잇고 경계에 wait 가 없으면 뗌 간격을 끼웁니다(Python battle_inputs.join_steps).
// (앱으로서 설명) '공격 뒤 바로 시점 복귀'처럼 두 시퀀스를 이어 실행할 때, 사이에 대기가 없으면 키 뗌 간격(kReleaseGapMs=35ms)을 끼워 '동작 사이 wait 필수' 규칙을 지킨다.
Json join_steps(const Json& first, const Json& second) {
    Json out = first;
    bool second_nonempty = second.is_array() && !second.empty();
    if (second_nonempty && !first.empty() && !has_wait(first.back()) && !has_wait(second[0]))
        out.push_back(Json{{"wait", common::kReleaseGapMs}});
    if (second.is_array())
        for (const auto& step : second) out.push_back(step);
    return out;
}

// resolve_start 는 시작 시퀀스의 {"goto": "inward"} 를 3시 방향 좌표로 바꿉니다(Python resolve_start(steps, 3)).
Json resolve_start(const Json& steps) {
    if (!steps.is_array()) return steps;
    Json out = Json::array();
    for (const auto& step : steps) {
        if (step == Json{{"goto", "inward"}}) out.push_back(goto_step(kInwardPoint3.first, kInwardPoint3.second));
        else out.push_back(step);
    }
    return out;
}

// is_plain_int 는 Python type(value) is int 와 같습니다(bool·실수는 아니다).
bool is_plain_int(const Json& value) {
    return value.is_number_integer();
}

// at 은 키가 없을 때 Python KeyError 문구("'key'")로 실패하는 접근입니다.
// (언어/문법 설명) 반환형 const Json& : 복사 없이 원래 JSON 안의 값을 참조로 돌려준다. object 가 살아 있는 동안만 유효하다.
const Json& at(const Json& object, const char* key) {
    if (!object.is_object()) throw std::invalid_argument(std::string("'") + key + "'");
    auto it = object.find(key);
    if (it == object.end()) throw std::invalid_argument(std::string("'") + key + "'");
    return *it;
}

}  // namespace

/*
 * (앱으로서 설명) 검사 순서: 시작 시퀀스 → 대상 3개(조준 거리 0~2200, 화살표 시간 1~3600000ms, 공격에 실제 입력이 있는지,
 *   조준+공격 / 조준+공격+복귀 결합 검사) → 퇴각 확인 간격 → 퇴각 3단계(open/click/confirm). 처음 실패한 곳에서 예외로 멈춘다.
 * (언어/문법 설명) 함수 안 지역 struct(Limit)와 std::array<Limit,2> 로 '검사할 필드 표'를 만들어 같은 검사 코드를 반복한다(데이터 주도).
 *   'for (const char* key : {"a", "b"})' 는 initializer_list 를 범위 for 로 도는 것.
 *   value.get<long long>() 은 JSON 숫자를 C++ 타입으로 꺼낸다. 부호 없는 큰 수는 unsigned 로 먼저 꺼내 변환한다.
 */
void validate_battle_inputs(const Json& data) {
    const int width = common::kDesktopWidth;
    const int height = common::kDesktopHeight;
    common::validate_sequence(resolve_start(at(data, "start")), width, height);
    if (data.contains("opening")) {
        for (const char* side : {"3", "6", "9", "12"}) {
            const auto& steps = data.at("opening").at(side);
            if (!(steps.is_array() && steps.empty())) common::validate_sequence(steps, width, height);
        }
    }
    if (data.contains("hp_offset_px")) {
        const auto& offset = data.at("hp_offset_px");
        if (!offset.is_number_integer() || offset < 0 || offset > 1080)
            throw std::invalid_argument("HP바 아래 거리는 0~1080 사이 정수여야 합니다.");
    }
    // 전투 모드·색상 식별 설정은 판단 계층과 같은 공용 검사를 쓴다.
    common::validate_color_settings(data);
    // 범위와 문구는 판단 계층 validate_battle_inputs 와 같다(저장 전에 UI 에서 먼저 알려 준다).
    for (const auto& [key, label] : {std::pair{"viewport_scale_x", "미니맵 가로 배율"}, std::pair{"viewport_scale_y", "미니맵 세로 배율"}}) {
        if (!data.contains(key)) continue;
        const auto& value = data.at(key);
        if (!value.is_number() || value.get<double>() < 1 || value.get<double>() > 100)
            throw std::invalid_argument(std::string(label) + "은 1~100 사이 숫자여야 합니다.");
    }
    for (const auto& [key, label, high] : {std::tuple{"view_margin_pct", "흰 사각형 여유", 45}, std::tuple{"ally_center_px", "아군 중앙 보정", 120}}) {
        if (!data.contains(key)) continue;
        const auto& value = data.at(key);
        if (!value.is_number_integer() || value.get<long long>() < 0 || value.get<long long>() > high)
            throw std::invalid_argument(std::string(label) + "은 0~" + std::to_string(high) + " 사이 정수여야 합니다.");
    }
    const Json& targets = at(data, "targets");
    if (!targets.is_array() || targets.size() != 3)
        throw std::invalid_argument("첫 번째부터 세 번째까지 대상 설정이 필요합니다.");
    int index = 1;
    for (const auto& target : targets) {
        struct Limit {
            const char* key;
            const char* label;
            long long minimum;
            long long maximum;
        };
        // 상한: lead_px 2200 은 1920×1080 대각선(약 2203px), pan_ms 3600000 은 1시간이다(Python 과 같다).
        const std::array<Limit, 2> limits = {Limit{"lead_px", "조준 거리", 0, 2200},
                                             Limit{"pan_ms", "화살표 시간", 1, 3600000}};
        for (const auto& limit : limits) {
            const Json& value = at(target, limit.key);
            bool ok = is_plain_int(value);
            if (ok) {
                long long number = value.is_number_unsigned() ? static_cast<long long>(value.get<unsigned long long>())
                                                              : value.get<long long>();
                ok = limit.minimum <= number && number <= limit.maximum;
            }
            if (!ok)
                throw std::invalid_argument(std::to_string(index) + "번째 대상 " + limit.label + "은 " +
                                            std::to_string(limit.minimum) + "~" + std::to_string(limit.maximum) +
                                            " 사이 정수여야 합니다.");
        }
        const Json& attack_steps = at(target, "attack");
        Json attack = at_aim(attack_steps, 960, 540);
        bool has_effect = false;
        if (attack_steps.is_array())
            for (const auto& step : attack_steps)
                if (step.is_object())
                    for (const char* key : {"keyboard", "keydown", "click", "mousedown", "keyboard_string"})
                        if (step.contains(key)) has_effect = true;
        if (!has_effect) throw std::invalid_argument(std::to_string(index) + "번째 대상의 공격 입력을 추가하세요.");
        common::validate_sequence(attack, width, height);
        common::validate_sequence(join_steps(attack, at(target, "return")), width, height);
        index++;
    }
    const Json& gap = at(data, "retreat_gap_ms");
    bool gap_ok = is_plain_int(gap);
    if (gap_ok) {
        long long number = gap.is_number_unsigned() ? static_cast<long long>(gap.get<unsigned long long>())
                                                    : gap.get<long long>();
        gap_ok = 0 <= number && number <= 3600000;
    }
    if (!gap_ok) throw std::invalid_argument("퇴각 확인 간격은 0~3600000ms 사이 정수여야 합니다.");
    const Json& retreat = at(data, "retreat");
    for (const char* stage : {"open", "click", "confirm"}) common::validate_sequence(at(retreat, stage), width, height);
}

}  // namespace pi::ui
