// common/sequence 의 검증·인코딩 테스트입니다.
// legacy/tests/test_hid_sequence.py 의 검증 부분과, tests/golden/sequence.py 가 만든 Python 결과와의 차분을 확인한다.
#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <sstream>
#include <string>

#include "common/sequence.hpp"

using pi::common::CompiledStep;
using pi::common::Json;
using pi::common::KeyCombo;
using pi::common::SequenceError;
using pi::common::StepKind;
using pi::common::validate_sequence;

namespace {

std::string error_of(const Json& sequence, int width = 1920, int height = 1080, bool require_wait = true) {
    try {
        validate_sequence(sequence, width, height, require_wait);
    } catch (const SequenceError& error) {
        return error.what();
    }
    return "";
}

Json combo_json(const KeyCombo& combo) { return Json::array({combo.modifiers, combo.keys}); }

// Python golden 의 compiled 형식으로 바꾼다(tests/golden/sequence.py 주석).
Json to_golden(const std::vector<CompiledStep>& steps) {
    Json out = Json::array();
    for (const auto& step : steps) {
        Json arg;
        switch (step.kind) {
        case StepKind::Goto: arg = Json::array({step.x, step.y}); break;
        case StepKind::Wait: arg = step.wait_ms; break;
        case StepKind::Click: case StepKind::MouseDown: case StepKind::MouseUp: arg = step.button_bits; break;
        case StepKind::Keyboard: case StepKind::KeyDown: case StepKind::KeyUp: arg = combo_json(step.combo); break;
        case StepKind::KeyboardString: {
            Json chars = Json::array();
            for (const auto& strokes : step.text) {
                Json list = Json::array();
                for (const auto& stroke : strokes) list.push_back(Json::array({stroke.modifiers, stroke.keys.at(0)}));
                chars.push_back(list);
            }
            arg = Json::array({chars, step.interval_ms, step.layout});
            break;
        }
        case StepKind::Release: arg = nullptr; break;
        }
        out.push_back(Json::array({step.name, arg}));
    }
    return out;
}

}  // namespace

TEST_CASE("a goto wait click sequence compiles to desktop pixels and HID button bits") {
    const auto steps = validate_sequence(Json::parse(R"([{"goto":{"x":1919,"y":1079}},{"wait":80},{"click":1}])"));
    REQUIRE(steps.size() == 3);
    CHECK(steps[0].kind == StepKind::Goto);
    CHECK(steps[0].x == 1919);
    CHECK(steps[0].y == 1079);
    CHECK(steps[1].wait_ms == 80);
    CHECK(steps[2].kind == StepKind::Click);
    CHECK(steps[2].button_bits == 2);
}

TEST_CASE("the entire sequence is validated before any input") {
    CHECK(error_of(Json::parse(R"([{"goto":{"x":30,"y":40}},{"click":1}])")) ==
          "step 1: explicit wait required between HID actions");
}

TEST_CASE("require_wait false allows consecutive actions") {
    CHECK(error_of(Json::parse(R"([{"goto":{"x":30,"y":40}},{"click":1}])"), 1920, 1080, false).empty());
}

TEST_CASE("mouse buttons need a preceding goto") {
    CHECK(error_of(Json::parse(R"([{"click":2}])")) == "step 0: goto required before absolute mouse button input");
}

TEST_CASE("buttons reject bool and float even when they equal a valid number") {
    CHECK(error_of(Json::parse(R"([{"goto":{"x":1,"y":1}},{"wait":1},{"click":true}])")) ==
          "step 2: button must be 1=right, 2=left, 3=middle");
    CHECK(error_of(Json::parse(R"([{"goto":{"x":1,"y":1}},{"wait":1},{"click":1.0}])")) ==
          "step 2: button must be 1=right, 2=left, 3=middle");
}

TEST_CASE("goto bounds exclude the screen size") {
    CHECK(error_of(Json::parse(R"([{"goto":{"x":1920,"y":0}}])")) == "step 0: goto out of screen bounds");
    CHECK(error_of(Json::parse(R"([{"goto":{"x":0,"y":-1}}])")) == "step 0: goto out of screen bounds");
    CHECK(error_of(Json::parse(R"([{"goto":{"x":0}}])")) == "step 0: goto requires {\"x\":int,\"y\":int}");
}

TEST_CASE("wait must be an integer between 1 and 3600000") {
    CHECK(error_of(Json::parse(R"([{"wait":0}])")) == "step 0: wait must be integer milliseconds 1..3600000");
    CHECK(error_of(Json::parse(R"([{"wait":3600001}])")) == "step 0: wait must be integer milliseconds 1..3600000");
    CHECK(error_of(Json::parse(R"([{"wait":true}])")) == "step 0: wait must be integer milliseconds 1..3600000");
    CHECK(error_of(Json::parse(R"([{"wait":3600000}])")).empty());
}

TEST_CASE("empty and oversized sequences are rejected") {
    CHECK(error_of(Json::array()) == "sequence must be a nonempty list of one-key dictionaries");
    CHECK(error_of(Json::object()) == "sequence must be a nonempty list of one-key dictionaries");
    Json big = Json::array();
    for (int i = 0; i < 10001; ++i) big.push_back({{"wait", 1}});
    CHECK(error_of(big) == "sequence exceeds 10000 steps");
}

TEST_CASE("combos merge modifiers and drop duplicate keys") {
    const auto combo = pi::common::parse_combo(" Ctrl + shift+A+a ");
    CHECK(combo.modifiers == 3);
    CHECK(combo.keys == std::vector<std::uint8_t>{4});
    CHECK_THROWS_AS(pi::common::parse_combo("ctrl++a"), SequenceError);
    CHECK_THROWS_AS(pi::common::parse_combo("a+b+c+d+e+f+g"), SequenceError);
}

TEST_CASE("unknown keys are quoted like Python repr") {
    CHECK(error_of(Json::parse(R"([{"keyboard":"it's"}])")) == "Unknown key \"it's\"");
    CHECK(error_of(Json::parse(R"([{"keyboard":"tab\\"}])")) == "Unknown key 'tab\\\\'");
}

TEST_CASE("korean text is typed as two-set jamo strokes") {
    const auto steps = validate_sequence(
        Json::parse(R"([{"keyboard_string":{"text":"한","interval_ms":20,"layout":"ko_2set"}}])"));
    REQUIRE(steps.size() == 1);
    REQUIRE(steps[0].text.size() == 1);
    // ㅎ=g(10), ㅏ=k(14), ㄴ=s(22)
    const auto& strokes = steps[0].text[0];
    REQUIRE(strokes.size() == 3);
    CHECK(strokes[0] == KeyCombo{0, {10}});
    CHECK(strokes[1] == KeyCombo{0, {14}});
    CHECK(strokes[2] == KeyCombo{0, {22}});
}

TEST_CASE("korean characters in the us layout point to ko_2set") {
    CHECK(error_of(Json::parse(R"([{"keyboard_string":{"text":"가","interval_ms":20}}])")) ==
          "Unsupported character '가'; set layout=\"ko_2set\" for Korean");
}

TEST_CASE("mouse and keyboard needs follow the commands used") {
    const auto mouse = validate_sequence(Json::parse(R"([{"goto":{"x":1,"y":1}}])"));
    const auto keys = validate_sequence(Json::parse(R"([{"keydown":"esc"}])"));
    const auto release = validate_sequence(Json::parse(R"([{"release":null}])"));
    CHECK(pi::common::needs_mouse(mouse));
    CHECK_FALSE(pi::common::needs_keyboard(mouse));
    CHECK(pi::common::needs_keyboard(keys));
    CHECK_FALSE(pi::common::needs_mouse(keys));
    CHECK_FALSE(pi::common::needs_mouse(release));
    CHECK_FALSE(pi::common::needs_keyboard(release));
}

TEST_CASE("absolute axis maps the screen edges to the HID logical range") {
    CHECK(pi::common::absolute_axis(0, 1920) == 0);
    CHECK(pi::common::absolute_axis(1919, 1920) == 32767);
    CHECK(pi::common::absolute_axis(1079, 1080) == 32767);
    CHECK(pi::common::absolute_axis(960, 1920) == 16392);
}

TEST_CASE("validate_sequence matches Python on every golden case") {
    std::ifstream file(std::string(PI_TEST_DATA) + "/sequence/cases.json");
    REQUIRE(file.good());
    const auto cases = Json::parse(file);
    REQUIRE(cases.size() > 1000);
    std::size_t mismatches = 0;
    for (std::size_t index = 0; index < cases.size(); ++index) {
        const auto& item = cases[index];
        std::string actual_error;
        Json actual;
        try {
            actual = to_golden(validate_sequence(item["input"], item["width"].get<int>(), item["height"].get<int>(),
                                                 item["require_wait"].get<bool>()));
        } catch (const SequenceError& error) {
            actual_error = error.what();
        }
        const bool same = item.contains("error") ? actual_error == item["error"].get<std::string>()
                                                 : actual_error.empty() && actual == item["compiled"];
        if (!same && ++mismatches <= 10) {
            UNSCOPED_INFO("case " << index << ": input=" << item["input"].dump().substr(0, 300)
                                  << "\n expected=" << (item.contains("error") ? item["error"].dump() : item["compiled"].dump().substr(0, 300))
                                  << "\n actual=" << (actual_error.empty() ? actual.dump().substr(0, 300) : actual_error));
        }
    }
    CHECK(mismatches == 0);
}
