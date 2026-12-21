// 전투 모드·색상 식별 설정의 기본값·읽기·검사 구현입니다(battle_color.hpp 설명 참고).
#include "common/battle_color.hpp"

#include <cmath>
#include <stdexcept>

namespace pi::common {

namespace {

// number_of 는 color 객체에서 key 의 숫자 값을 읽습니다(없거나 숫자가 아니면 표의 기본값).
// 일부 칸만 저장된 옛 파일도 읽히게, 칸 하나가 빠져도 전체를 버리지 않는다.
double number_of(const nlohmann::json& color, const ColorField& field) {
    if (!color.is_object() || !color.contains(field.key)) return field.fallback;
    const auto& value = color.at(field.key);
    if (value.is_boolean()) return value.get<bool>() ? 1 : 0;
    if (value.is_number()) return value.get<double>();
    return field.fallback;
}

// field_info 는 키 이름의 설정 칸을 찾습니다(없으면 std::logic_error).
// ColorSettings 를 채우는 코드가 표에 없는 키를 쓰면 개발 중에 바로 드러나게 한다.
const ColorField& field_info(const char* key) {
    for (const auto& field : kColorFields)
        if (std::string(field.key) == key) return field;
    throw std::logic_error(std::string("unknown color field ") + key);
}

}  // namespace

nlohmann::json default_color_json() {
    nlohmann::json color = nlohmann::json::object();
    for (const auto& field : kColorFields) {
        if (field.kind == ColorFieldKind::Toggle) color[field.key] = field.fallback != 0;
        else if (field.kind == ColorFieldKind::Integer) color[field.key] = static_cast<long long>(field.fallback);
        else color[field.key] = field.fallback;
    }
    return color;
}

bool is_color_mode(const nlohmann::json& battle_data) {
    return battle_data.is_object() && battle_data.contains("battle_mode") && battle_data.at("battle_mode").is_string() &&
           battle_data.at("battle_mode").get<std::string>() == kBattleModeColor;
}

ColorSettings color_settings(const nlohmann::json& battle_data) {
    const nlohmann::json color = battle_data.is_object() && battle_data.contains("color") ? battle_data.at("color")
                                                                                          : nlohmann::json::object();
    auto integer = [&](const char* key) { return static_cast<int>(std::lround(number_of(color, field_info(key)))); };
    auto real = [&](const char* key) { return number_of(color, field_info(key)); };
    auto toggle = [&](const char* key) { return number_of(color, field_info(key)) != 0; };
    ColorSettings s;
    s.h_min = integer("h_min");
    s.h_max = integer("h_max");
    s.s_min = integer("s_min");
    s.s_max = integer("s_max");
    s.v_min = integer("v_min");
    s.v_max = integer("v_max");
    s.open_px = integer("open_px");
    s.close_px = integer("close_px");
    s.min_area = integer("min_area");
    s.group_gap_px = integer("group_gap_px");
    s.density_px = integer("density_px");
    s.assoc_px = real("assoc_px");
    s.assoc_relaxed_px = real("assoc_relaxed_px");
    s.skin_dx = integer("skin_dx");
    s.skin_dy = integer("skin_dy");
    s.ally_offset_px = integer("ally_offset_px");
    s.phase_correlation = toggle("phase_correlation");
    s.min_response = real("min_response");
    s.motion_gap_ms = integer("motion_gap_ms");
    s.border_match = toggle("border_match");
    s.border_min_score = real("border_min_score");
    s.profile_learning = toggle("profile_learning");
    s.learning_rate = real("learning_rate");
    s.max_extra_moves = integer("max_extra_moves");
    s.settle_ms = integer("settle_ms");
    s.save_overlay = toggle("save_overlay");
    return s;
}

void validate_color_settings(const nlohmann::json& battle_data) {
    if (battle_data.contains("battle_mode")) {
        const auto& mode = battle_data.at("battle_mode");
        if (!mode.is_string() || (mode.get<std::string>() != kBattleModeHp && mode.get<std::string>() != kBattleModeColor))
            throw std::invalid_argument("전투 모드는 hp 또는 color 여야 합니다.");
    }
    if (!battle_data.contains("color")) return;
    const auto& color = battle_data.at("color");
    if (!color.is_object()) throw std::invalid_argument("색상 식별 설정 형식이 올바르지 않습니다.");
    for (const auto& field : kColorFields) {
        if (!color.contains(field.key)) continue;
        const auto& value = color.at(field.key);
        const std::string label = field.label;
        if (field.kind == ColorFieldKind::Toggle) {
            if (!value.is_boolean()) throw std::invalid_argument(label + "은 켜기/끄기 값이어야 합니다.");
            continue;
        }
        const bool ok_type = field.kind == ColorFieldKind::Integer ? value.is_number_integer() : value.is_number();
        const auto range = [&](double v) {
            return std::abs(v - std::round(v)) < 1e-9 ? std::to_string(static_cast<long long>(std::round(v)))
                                                       : std::to_string(v).substr(0, 4);
        };
        if (!ok_type || value.get<double>() < field.minimum || value.get<double>() > field.maximum)
            throw std::invalid_argument(label + "은 " + range(field.minimum) + "~" + range(field.maximum) + " 사이 " +
                                        (field.kind == ColorFieldKind::Integer ? "정수" : "숫자") + "여야 합니다.");
    }
    const ColorSettings s = color_settings(battle_data);
    if (s.s_min > s.s_max) throw std::invalid_argument("채도 최소는 채도 최대보다 클 수 없습니다.");
    if (s.v_min > s.v_max) throw std::invalid_argument("밝기 최소는 밝기 최대보다 클 수 없습니다.");
}

}  // namespace pi::common
