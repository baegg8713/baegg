// 전투 모드·색상 식별 설정 표(common/battle_color)의 기본값·읽기·검사 테스트.
#include <catch2/catch_test_macros.hpp>

#include <stdexcept>

#include <nlohmann/json.hpp>

#include "common/battle_color.hpp"

using namespace pi;
using json = nlohmann::json;

TEST_CASE("battle mode defaults to hp bars unless color is chosen explicitly") {
    CHECK_FALSE(common::is_color_mode(json::object()));
    CHECK_FALSE(common::is_color_mode(json{{"battle_mode", "hp"}}));
    CHECK_FALSE(common::is_color_mode(json{{"battle_mode", 2}}));
    CHECK(common::is_color_mode(json{{"battle_mode", "color"}}));
}

TEST_CASE("color settings fall back to the magenta defaults for missing or malformed fields") {
    const common::ColorSettings defaults = common::color_settings(json::object());
    CHECK(defaults.h_min == 140);
    CHECK(defaults.h_max == 160);
    CHECK(defaults.s_min == 150);
    CHECK(defaults.v_min == 130);
    CHECK(defaults.min_area == 50);
    CHECK(defaults.max_extra_moves == 3);
    CHECK(defaults.learning_rate == 0.2);
    CHECK(defaults.phase_correlation);

    const json data = {{"color", {{"h_min", 10}, {"h_max", "x"}, {"save_overlay", false}, {"skin_dy", 80}}}};
    const common::ColorSettings custom = common::color_settings(data);
    CHECK(custom.h_min == 10);
    CHECK(custom.h_max == 160);
    CHECK_FALSE(custom.save_overlay);
    CHECK(custom.skin_dy == 80);
}

TEST_CASE("default color json has every field of the table with its kind") {
    const json color = common::default_color_json();
    for (const auto& field : common::kColorFields) {
        REQUIRE(color.contains(field.key));
        if (field.kind == common::ColorFieldKind::Toggle) CHECK(color[field.key].is_boolean());
        else if (field.kind == common::ColorFieldKind::Integer) CHECK(color[field.key].is_number_integer());
        else CHECK(color[field.key].is_number());
    }
    CHECK_NOTHROW(common::validate_color_settings(json{{"battle_mode", "color"}, {"color", color}}));
}

TEST_CASE("color settings validation names the field and its range") {
    auto message = [](const json& data) {
        try {
            common::validate_color_settings(data);
        } catch (const std::invalid_argument& error) {
            return std::string(error.what());
        }
        return std::string();
    };
    CHECK(message(json{{"battle_mode", "auto"}}) == "전투 모드는 hp 또는 color 여야 합니다.");
    CHECK(message(json{{"color", {{"h_max", 180}}}}) == "Hue 최대은 0~179 사이 정수여야 합니다.");
    CHECK(message(json{{"color", {{"open_px", 1.5}}}}) == "Opening 커널은 1~15 사이 정수여야 합니다.");
    CHECK(message(json{{"color", {{"phase_correlation", 1}}}}) == "배경 이동량 측정(Phase Correlation)은 켜기/끄기 값이어야 합니다.");
    CHECK(message(json{{"color", {{"s_min", 200}, {"s_max", 100}}}}) == "채도 최소는 채도 최대보다 클 수 없습니다.");
    // Hue 는 원형이라 최소가 최대보다 커도 된다(빨강 계열).
    CHECK(message(json{{"color", {{"h_min", 170}, {"h_max", 10}}}}).empty());
}
