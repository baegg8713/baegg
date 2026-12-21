// 입력 설정 구현입니다(input_settings.hpp 설명 참고).
#include "common/input_settings.hpp"

#include <stdexcept>

#include "common/sequence.hpp"

namespace pi::common {

using nlohmann::json;

namespace {

// is_target_goto 는 단계가 goto "target" 인지 돌려줍니다.
// 자리표시 이름을 찾는 곳(검사·좌표 치환)이 같은 판정을 쓰게 한다.
bool is_target_goto(const json& step) {
    return step.is_object() && step.size() == 1 && step.contains("goto") && step["goto"] == kTargetPoint;
}

// kind_by_key 는 설정 파일 키로 종류를 찾습니다(모르는 키는 std::invalid_argument).
// 오타 난 키가 조용히 무시되면 사용자가 바꾼 값이 반영되지 않은 이유를 알 수 없어 거절한다.
InputKind kind_by_key(const std::string& key) {
    for (const auto& info : kInputKinds)
        if (key == info.key) return info.kind;
    throw std::invalid_argument("모르는 입력 종류: " + key);
}

}  // namespace

const InputKindInfo& input_kind_info(InputKind kind) {
    for (const auto& info : kInputKinds)
        if (info.kind == kind) return info;
    throw std::invalid_argument("입력 종류 표에 없는 값");
}

json default_input_steps(InputKind kind) {
    switch (kind) {
        case InputKind::HunterClick:
            return json::array({json{{"goto", kTargetPoint}}, json{{"wait", 80}}, json{{"click", 1}}});
        case InputKind::CombatMode: return json::array({json{{"keyboard", "a"}}});
        case InputKind::CombatSetup: return json::array({json{{"keyboard", "f"}}});
        case InputKind::IdleRecovery:
        case InputKind::LeaderRevive: {
            const bool leader = kind == InputKind::LeaderRevive;
            return json::array({
                {{"goto", {{"x", 1025}, {"y", 625}}}}, {{"wait", 500}}, {{"click", 2}}, {{"wait", 500}},
                {{"goto", {{"x", leader ? 1050 : 1125}, {"y", leader ? 625 : 593}}}},
                {{"wait", 500}}, {{"click", 2}}, {{"wait", 500}}, {{"keyboard", "enter"}}
            });
        }
        case InputKind::RejectionMove:
            return json::array({json{{"goto", {{"x", 1400}, {"y", 200}}}}, json{{"wait", 100}}});
        case InputKind::Satiety:
        case InputKind::PortraitBaseline:
        case InputKind::MemberRevive:
        case InputKind::Manual:
        case InputKind::Reconnect:
        case InputKind::RejectionNotice:
        case InputKind::Battle:
        case InputKind::Retreat: break;
    }
    throw std::invalid_argument(std::string(input_kind_info(kind).label) + " 은 입력 설정에서 고치는 시퀀스가 아닙니다.");
}

json resolve_target(const json& steps, int x, int y) {
    json out = json::array();
    for (const auto& step : steps) out.push_back(is_target_goto(step) ? json{{"goto", {{"x", x}, {"y", y}}}} : step);
    return out;
}

void validate_input_steps(InputKind kind, const json& steps) {
    const std::string label = input_kind_info(kind).label;
    if (input_kind_info(kind).source != SequenceSource::Settings)
        throw std::invalid_argument(label + " 은 입력 설정에서 고치는 시퀀스가 아닙니다.");
    json checked = steps;
    if (kind == InputKind::HunterClick) {
        bool has_target = false;
        if (steps.is_array())
            for (const auto& step : steps) has_target = has_target || is_target_goto(step);
        // 좌표 없이 클릭만 하면 엉뚱한 곳을 누르므로 몬스터 좌표로 이동하는 단계를 반드시 둔다.
        if (!has_target) throw std::invalid_argument(label + ": goto \"target\" 이 하나 이상 있어야 합니다.");
        checked = resolve_target(steps, kDesktopWidth / 2, kDesktopHeight / 2);
    }
    try {
        validate_sequence(checked, kDesktopWidth, kDesktopHeight);
    } catch (const std::invalid_argument& error) {
        throw std::invalid_argument(label + ": " + error.what());
    }
}

InputSettings InputSettings::defaults() {
    InputSettings settings;
    for (const auto& info : kInputKinds) {
        settings.priorities[info.kind] = info.default_priority;
        if (info.source == SequenceSource::Settings) settings.sequences[info.kind] = default_input_steps(info.kind);
    }
    return settings;
}

InputSettings InputSettings::from_json(const json& data) {
    InputSettings settings = defaults();
    if (!data.is_object()) throw std::invalid_argument("입력 설정은 JSON 객체여야 합니다.");
    for (const auto& [key, value] : data.items())
        if (key != "priorities" && key != "sequences") throw std::invalid_argument("모르는 입력 설정 키: " + key);
    if (data.contains("priorities")) {
        const auto& priorities = data["priorities"];
        if (!priorities.is_object()) throw std::invalid_argument("priorities 는 객체여야 합니다.");
        for (const auto& [key, value] : priorities.items()) {
            if (key == "login_tab") continue;  // 이전 버전의 자동 Tab 설정
            const InputKind kind = kind_by_key(key);
            if (kind == InputKind::Retreat) continue;   // 퇴각은 고정이라 파일 값은 쓰지 않는다
            if (!value.is_number_integer() || value.get<int>() < kMinInputPriority ||
                value.get<int>() > kMaxInputPriority)
                throw std::invalid_argument(std::string(input_kind_info(kind).label) + " 우선순위는 " +
                                            std::to_string(kMinInputPriority) + "~" +
                                            std::to_string(kMaxInputPriority) + " 사이의 정수여야 합니다.");
            settings.priorities[kind] = value.get<int>();
        }
    }
    if (data.contains("sequences")) {
        const auto& sequences = data["sequences"];
        if (!sequences.is_object()) throw std::invalid_argument("sequences 는 객체여야 합니다.");
        for (const auto& [key, value] : sequences.items()) {
            if (key == "login_tab") continue;  // 이전 버전의 자동 Tab 설정
            const InputKind kind = kind_by_key(key);
            if (kind == InputKind::IdleRecovery) continue;  // 이전 버전의 Esc 복구 설정
            // Upgrade the old wait/Enter presets without replacing custom sequences.
            if (kind == InputKind::LeaderRevive &&
                (value == json::array({{{"wait", 500}}, {{"keyboard", "enter"}}}) ||
                 value == json::array({{{"wait", 4000}}, {{"keyboard", "enter"}}}))) continue;
            validate_input_steps(kind, value);
            settings.sequences[kind] = value;
        }
    }
    return settings;
}

json InputSettings::to_json() const {
    json priorities_json = json::object();
    json sequences_json = json::object();
    for (const auto& info : kInputKinds) {
        priorities_json[info.key] = priority(info.kind);
        if (info.source == SequenceSource::Settings) sequences_json[info.key] = steps(info.kind);
    }
    return json{{"priorities", priorities_json}, {"sequences", sequences_json}};
}

int InputSettings::priority(InputKind kind) const {
    if (kind == InputKind::Retreat) return kRetreatPriority;
    const auto it = priorities.find(kind);
    return it != priorities.end() ? it->second : input_kind_info(kind).default_priority;
}

const json& InputSettings::steps(InputKind kind) const {
    const auto it = sequences.find(kind);
    if (it == sequences.end())
        throw std::invalid_argument(std::string(input_kind_info(kind).label) + " 시퀀스가 입력 설정에 없습니다.");
    return it->second;
}

}  // namespace pi::common
