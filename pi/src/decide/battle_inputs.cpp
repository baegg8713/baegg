// 전투 입력 설정 구현입니다(battle_inputs.hpp 설명 참고).
#include "decide/battle_inputs.hpp"

#include <set>
#include <string>

#include "common/sequence.hpp"
#include "decide/errors.hpp"

namespace pi::decide {

namespace {

// field 는 JSON 객체의 key 값을 꺼내고, 없으면 Python KeyError 문구("'key'")의 DecisionError 를 냅니다.
// 설정 파일이 깨졌을 때 로그 문구를 Python 판과 같게 하려고 둡니다.
const Json& field(const Json& object, const char* key) {
    if (!object.is_object()) throw DecisionError("'" + std::string(object.type_name()) + "' object is not subscriptable");
    auto it = object.find(key);
    if (it == object.end()) throw DecisionError("'" + std::string(key) + "'");
    return *it;
}

// check_sequence 는 시퀀스를 1920×1080 기준으로 검증하고, 오류를 DecisionError 로 바꿉니다.
// common 의 검증 예외를 판단 계층 오류 하나로 다루려고 둡니다.
void check_sequence(const Json& sequence) {
    try {
        common::validate_sequence(sequence, common::kDesktopWidth, common::kDesktopHeight);
    } catch (const std::invalid_argument& error) {
        throw DecisionError(error.what());
    }
}

// has_key 는 단계가 객체이고 key 명령을 갖는지입니다(Python 'key' in step).
// 단계가 dict 가 아닐 때도 예외 없이 false 로 다루려고 둡니다.
bool has_key(const Json& step, const char* key) { return step.is_object() && step.contains(key); }

// gap_step 은 35ms 간격(kReleaseGapMs) 대기 단계입니다.
// 앞 입력의 뗌과 다음 입력 사이 간격을 한 곳에서 만들어 at_aim·join_steps 가 같은 값을 쓰게 한다.
Json gap_step() { return Json{{"wait", common::kReleaseGapMs}}; }

}  // namespace

msg::PointI inward_point(int direction) {
    switch (direction) {
        case 3: return {760, 540};
        case 6: return {960, 340};
        case 9: return {1160, 540};
        case 12: return {960, 740};
        default: throw DecisionError(std::to_string(direction));
    }
}

Json default_retreat() {
    return Json{{"open", Json::array({Json{{"keyboard", "esc"}}})},
                {"click", Json::array({Json{{"goto", {{"x", 960}, {"y", 540}}}}, gap_step(), Json{{"click", 2}}})},
                {"confirm", Json::array({Json{{"keyboard", "enter"}}})}};
}

Json default_battle_inputs() {
    Json start = Json::array({Json{{"keyboard", "q"}}, Json{{"wait", 10}}, Json{{"keyboard", "6"}}, Json{{"wait", 10}},
                              Json{{"goto", "inward"}}, Json{{"wait", 10}}, Json{{"click", 1}}});
    Json targets = Json::array();
    for (int i = 0; i < 3; ++i) {
        targets.push_back(Json{
            {"lead_px", 200},
            {"pan_ms", 50},
            {"attack", Json::array({gap_step(), Json{{"keyboard", "e"}}, Json{{"wait", 2000}}})},
            {"return", Json::array({Json{{"keyboard", "3"}}, Json{{"wait", 50}}, Json{{"keyboard", "3"}}})},
        });
    }
    return Json{{"start", start}, {"targets", targets}, {"retreat_gap_ms", 250}, {"retreat", default_retreat()}};
}

Json goto_step(const msg::PointI& point) { return Json{{"goto", {{"x", point.x}, {"y", point.y}}}}; }

Json resolve_start(const Json& steps, int direction) {
    const Json inward = Json{{"goto", "inward"}};
    Json out = Json::array();
    for (const auto& step : steps) out.push_back(step == inward ? goto_step(inward_point(direction)) : step);
    return out;
}

Json at_aim(const Json& steps, const msg::PointI& point) {
    Json out = Json::array({goto_step(point)});
    const bool starts_with_wait = !steps.empty() && has_key(steps[0], "wait");
    if (!starts_with_wait) out.push_back(gap_step());
    for (const auto& step : steps) out.push_back(step);
    return out;
}

Json join_steps(const Json& first, const Json& second) {
    Json out = first;
    if (!second.empty() && !has_key(first.back(), "wait") && !has_key(second[0], "wait")) out.push_back(gap_step());
    for (const auto& step : second) out.push_back(step);
    return out;
}

void validate_battle_inputs(const Json& data) {
    // 'inward' 를 좌표로 풀어야 goto 검증이 되므로 임의 방향(3시)으로 해석해 본다.
    check_sequence(resolve_start(field(data, "start"), 3));
    const Json& targets = field(data, "targets");
    if (!targets.is_array() || targets.size() != 3)
        throw DecisionError("첫 번째부터 세 번째까지 대상 설정이 필요합니다.");
    int index = 0;
    for (const auto& target : targets) {
        ++index;
        struct Range {
            const char* key;
            const char* label;
            long long minimum;
            long long maximum;
        };
        for (const Range& range : {Range{"lead_px", "조준 거리", 0, 2200}, Range{"pan_ms", "화살표 시간", 1, 3600000}}) {
            const Json& value = field(target, range.key);
            if (!value.is_number_integer() || value.get<long long>() < range.minimum ||
                value.get<long long>() > range.maximum)
                throw DecisionError(std::to_string(index) + "번째 대상 " + range.label + "은 " +
                                    std::to_string(range.minimum) + "~" + std::to_string(range.maximum) +
                                    " 사이 정수여야 합니다.");
        }
        const Json& attack_steps = field(target, "attack");
        const Json attack = at_aim(attack_steps, {960, 540});
        static const std::set<std::string> effects{"keyboard", "keydown", "click", "mousedown", "keyboard_string"};
        bool has_effect = false;
        if (attack_steps.is_array())
            for (const auto& step : attack_steps)
                if (step.is_object())
                    for (auto it = step.begin(); it != step.end(); ++it)
                        if (effects.count(it.key())) has_effect = true;
        if (!has_effect) throw DecisionError(std::to_string(index) + "번째 대상의 공격 입력을 추가하세요.");
        check_sequence(attack);
        check_sequence(join_steps(attack, field(target, "return")));
    }
    const Json& gap = field(data, "retreat_gap_ms");
    if (!gap.is_number_integer() || gap.get<long long>() < 0 || gap.get<long long>() > 3600000)
        throw DecisionError("퇴각 확인 간격은 0~3600000ms 사이 정수여야 합니다.");
    const Json& retreat = field(data, "retreat");
    for (const char* stage : {"open", "click", "confirm"}) check_sequence(field(retreat, stage));
}

}  // namespace pi::decide
