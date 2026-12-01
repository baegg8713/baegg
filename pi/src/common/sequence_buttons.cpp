// 시퀀스 버튼 목록과 휴대폰 버튼 배정 구현입니다(sequence_buttons.hpp 설명 참고).
#include "common/sequence_buttons.hpp"

#include <stdexcept>

#include "common/sequence.hpp"

namespace pi::common {

using nlohmann::json;

namespace {

// key_at 은 객체의 키를 읽고, 없으면 Python KeyError 와 같은 문구("'name'")로 실패합니다.
// 예전 Python 판과 UI 테스트가 이 문구를 기대한다.
const json& key_at(const json& object, const char* key) {
    if (!object.is_object()) throw std::invalid_argument(std::string("'") + key + "'");
    auto it = object.find(key);
    if (it == object.end()) throw std::invalid_argument(std::string("'") + key + "'");
    return *it;
}

// is_blank 는 ASCII 공백만 있는 문자열인지입니다(Python str.strip() 이 빈 문자열이 되는 경우).
// 공백뿐인 이름은 화면에서 빈 버튼처럼 보여 거절한다.
bool is_blank(const std::string& text) {
    return text.find_first_not_of(" \t\n\r\v\f") == std::string::npos;
}

}  // namespace

std::vector<SequenceButton> parse_sequence_buttons(const json& data) {
    if (!data.is_array()) throw std::invalid_argument("시퀀스 버튼 목록 형식 오류");
    std::vector<SequenceButton> items;
    for (const auto& item : data) {
        const json& name = key_at(item, "name");
        if (!name.is_string() || is_blank(name.get<std::string>()))
            throw std::invalid_argument("버튼 이름이 비어 있습니다.");
        const json& steps = key_at(item, "steps");
        validate_sequence(steps, kDesktopWidth, kDesktopHeight);
        items.push_back(SequenceButton{name.get<std::string>(), steps});
    }
    return items;
}

MobileSlots MobileSlots::from_json(const json& data) {
    if (!data.is_object() || !data.contains("slots"))
        throw std::invalid_argument("휴대폰 버튼 배정은 {\"slots\": [...]} 형식이어야 합니다.");
    const json& list = data["slots"];
    if (!list.is_array() || list.size() != kMobileSlotCount)
        throw std::invalid_argument("휴대폰 버튼 배정은 " + std::to_string(kMobileSlotCount) + "칸이어야 합니다.");
    MobileSlots slots;
    for (std::size_t i = 0; i < slots.names.size(); i++) {
        // null 은 예전에 손으로 적은 빈 칸으로 보고 받아 준다.
        if (list[i].is_null()) continue;
        if (!list[i].is_string())
            throw std::invalid_argument(std::to_string(i + 1) + "번 칸은 버튼 이름(문자열)이어야 합니다.");
        slots.names[i] = list[i].get<std::string>();
    }
    return slots;
}

json MobileSlots::to_json() const {
    json list = json::array();
    for (const auto& name : names) list.push_back(name);
    return json{{"slots", std::move(list)}};
}

MobileSlots MobileSlots::first_buttons(const std::vector<SequenceButton>& buttons) {
    MobileSlots slots;
    for (std::size_t i = 0; i < slots.names.size() && i < buttons.size(); i++) slots.names[i] = buttons[i].name;
    return slots;
}

void MobileSlots::validate(const std::vector<SequenceButton>& buttons) const {
    for (std::size_t i = 0; i < names.size(); i++) {
        if (names[i].empty()) continue;
        bool found = false;
        for (const auto& button : buttons) found = found || button.name == names[i];
        if (!found)
            throw std::invalid_argument(std::to_string(i + 1) + "번 칸의 '" + names[i] +
                                        "' 버튼이 시퀀스 목록에 없습니다.");
    }
}

std::array<MobileSlotView, kMobileSlotCount> resolve_mobile_slots(const std::optional<MobileSlots>& slots,
                                                                   const std::vector<SequenceButton>& buttons) {
    const MobileSlots chosen = slots ? *slots : MobileSlots::first_buttons(buttons);
    std::array<MobileSlotView, kMobileSlotCount> views{};
    for (std::size_t i = 0; i < views.size(); i++) {
        views[i].name = chosen.names[i];
        if (views[i].name.empty()) continue;
        for (std::size_t b = 0; b < buttons.size(); b++) {
            if (buttons[b].name == views[i].name) {
                views[i].index = b;
                break;
            }
        }
    }
    return views;
}

}  // namespace pi::common
