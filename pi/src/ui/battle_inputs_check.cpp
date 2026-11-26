#include "ui/battle_inputs_check.hpp"

#include <array>
#include <stdexcept>
#include <string>

#include "common/sequence.hpp"

namespace pi::ui {

namespace {

using Json = nlohmann::json;

// goto_step 은 좌표 이동 단계 {"goto": {"x", "y"}} 를 만듭니다.
Json goto_step(int x, int y) {
    return Json{{"goto", {{"x", x}, {"y", y}}}};
}

// has_wait 은 단계가 wait 키를 가진 객체인지입니다(Python 'wait' in step).
bool has_wait(const Json& step) {
    return step.is_object() && step.contains("wait");
}

// at_aim 은 조준점으로 이동하는 단계를 공격 시퀀스 앞에 붙입니다(Python battle_inputs.at_aim).
// 공격 시퀀스가 wait 로 시작하지 않으면 뗌 간격(35ms)을 사이에 넣는다.
Json at_aim(const Json& steps, int x, int y) {
    Json out = Json::array({goto_step(x, y)});
    if (!(steps.is_array() && !steps.empty() && has_wait(steps[0])))
        out.push_back(Json{{"wait", common::kReleaseGapMs}});
    if (steps.is_array())
        for (const auto& step : steps) out.push_back(step);
    return out;
}

// join_steps 는 두 시퀀스를 잇고 경계에 wait 가 없으면 뗌 간격을 끼웁니다(Python battle_inputs.join_steps).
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
const Json& at(const Json& object, const char* key) {
    if (!object.is_object()) throw std::invalid_argument(std::string("'") + key + "'");
    auto it = object.find(key);
    if (it == object.end()) throw std::invalid_argument(std::string("'") + key + "'");
    return *it;
}

}  // namespace

void validate_battle_inputs(const Json& data) {
    const int width = common::kDesktopWidth;
    const int height = common::kDesktopHeight;
    common::validate_sequence(resolve_start(at(data, "start")), width, height);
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
