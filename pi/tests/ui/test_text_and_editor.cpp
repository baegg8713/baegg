/*
 * [파일 개요] tests/ui/test_text_and_editor.cpp
 * (앱으로서 설명) UI 의 순수 로직을 시험한다: 입력 칸 문자열을 Python 과 같은 규칙으로 숫자로 읽기(python_int/python_float),
 *   시퀀스 편집기(SequenceEditorModel: 단계 목록 보기·선택·교체·이동·삭제·검사), 전투 입력 검증 문구, 미리보기 크기 맞추기·JPEG 디코딩.
 * (개발지식을 위한 설명) ImGui 화면 코드와 그 뒤의 "모델"을 나눈 덕분에 창 없이 버튼 동작을 함수 호출로 시험할 수 있다(Model-View 분리).
 *   오류 문구는 Python 판과 같은 영어/한국어 문장으로 비교한다(사용자가 보는 문구가 계약이다).
 * (언어/문법 설명) error_of(const auto& action) 는 C++20 축약 템플릿 함수다. std::exception 계열 예외를 잡아 메시지를 돌려준다.
 */
#include <catch2/catch_test_macros.hpp>

#include <string>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>

#include "messages/common.hpp"
#include "ui/battle_inputs_check.hpp"
#include "ui/preview.hpp"
#include "ui/sequence_editor_model.hpp"
#include "ui/text.hpp"

using nlohmann::json;
using namespace pi::ui;

namespace {

std::string error_of(const auto& action) {
    try {
        action();
    } catch (const std::exception& error) {
        return error.what();
    }
    return "";
}

json default_battle_inputs() {
    return json::parse(R"({"start": [{"keyboard": "q"}, {"wait": 10}, {"keyboard": "6"}, {"wait": 10}, {"goto": "inward"}, {"wait": 10}, {"click": 1}],
      "targets": [
        {"lead_px": 200, "pan_ms": 50, "attack": [{"wait": 35}, {"keyboard": "e"}, {"wait": 2000}], "return": [{"keyboard": "3"}, {"wait": 50}, {"keyboard": "3"}]},
        {"lead_px": 200, "pan_ms": 50, "attack": [{"wait": 35}, {"keyboard": "e"}, {"wait": 2000}], "return": [{"keyboard": "3"}, {"wait": 50}, {"keyboard": "3"}]},
        {"lead_px": 200, "pan_ms": 50, "attack": [{"wait": 35}, {"keyboard": "e"}, {"wait": 2000}], "return": [{"keyboard": "3"}, {"wait": 50}, {"keyboard": "3"}]}],
      "retreat_gap_ms": 250,
      "retreat": {"open": [{"keyboard": "esc"}], "click": [{"goto": {"x": 960, "y": 540}}, {"wait": 35}, {"click": 2}], "confirm": [{"keyboard": "enter"}]}})");
}

}  // namespace

// (앱으로서 설명) 입력 칸의 정수는 공백·부호·밑줄 숫자 구분을 Python int() 처럼 받아들인다.
TEST_CASE("python_int accepts whitespace, sign and digit underscores like Python int") {
    CHECK(python_int(" 7 ") == 7);
    CHECK(python_int("-80") == -80);
    CHECK(python_int("+5") == 5);
    CHECK(python_int("1_000") == 1000);
    CHECK(error_of([] { python_int("a"); }) == "invalid literal for int() with base 10: 'a'");
    CHECK(error_of([] { python_int("1__0"); }) == "invalid literal for int() with base 10: '1__0'");
    CHECK(error_of([] { python_int(""); }) == "invalid literal for int() with base 10: ''");
    CHECK(error_of([] { python_int("1.5"); }) == "invalid literal for int() with base 10: '1.5'");
}

// (앱으로서 설명) 실수 입력도 Python float() 처럼 읽고 같은 오류 문구를 낸다.
TEST_CASE("python_float parses like Python float and reports the Python message") {
    CHECK(python_float(" -70 ") == -70.0);
    CHECK(python_float("1e2") == 100.0);
    CHECK(error_of([] { python_float("abc"); }) == "could not convert string to float: 'abc'");
    CHECK(error_of([] { python_float("0x10"); }) == "could not convert string to float: '0x10'");
}

// (앱으로서 설명) Y 보정 값 표시는 Python 의 '%+g' 형식과 같다(예: +10, -80).
TEST_CASE("format_plus_g matches Python plus g formatting") {
    CHECK(format_plus_g(-70.0) == "-70");
    CHECK(format_plus_g(12.5) == "+12.5");
}

// (앱으로서 설명) 편집기 입력(명령 + 인자 문자열)을 시퀀스 JSON 단계로 바꾼다.
TEST_CASE("make_step converts editor arguments to the JSON value of each command") {
    CHECK(make_step("goto", "960,540", "us", {}) == json{{"goto", {{"x", 960}, {"y", 540}}}});
    CHECK(make_step("goto", "1, 2", "us", {}) == json{{"goto", {{"x", 1}, {"y", 2}}}});
    CHECK(make_step("goto", "inward", "us", {"inward"}) == json{{"goto", "inward"}});
    CHECK(make_step("wait", "100", "us", {}) == json{{"wait", 100}});
    CHECK(make_step("click", "1", "us", {}) == json{{"click", 1}});
    CHECK(make_step("keyboard", "ctrl+c", "us", {}) == json{{"keyboard", "ctrl+c"}});
    CHECK(make_step("keyboard_string", "안녕", "ko_2set", {}) ==
          json{{"keyboard_string", {{"text", "안녕"}, {"interval_ms", 80}, {"layout", "ko_2set"}}}});
    CHECK(make_step("release", "anything", "us", {}) == json{{"release", nullptr}});
}

// (앱으로서 설명) goto 인자 오류를 Python 과 같은 문구로 알린다.
TEST_CASE("make_step reports goto argument errors with the Python messages") {
    CHECK(error_of([] { make_step("goto", "a", "us", {}); }) == "invalid literal for int() with base 10: 'a'");
    CHECK(error_of([] { make_step("goto", "1,2,3", "us", {}); }) == "too many values to unpack (expected 2)");
    CHECK(error_of([] { make_step("goto", "5", "us", {}); }) == "not enough values to unpack (expected 2, got 1)");
    CHECK(error_of([] { make_step("goto", "inward", "us", {}); }) == "invalid literal for int() with base 10: 'inward'");
    CHECK(error_of([] { make_step("wait", "x", "us", {}); }) == "invalid literal for int() with base 10: 'x'");
}

// (앱으로서 설명) 단계 목록은 번호 붙은 JSON 한 줄씩으로 보인다.
TEST_CASE("SequenceEditorModel lists steps as numbered Python json dumps lines") {
    SequenceEditorModel editor;
    editor.add();
    editor.command = "wait";
    editor.argument = "50";
    editor.add();
    auto lines = editor.lines();
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] == R"(1. {"goto": {"x": 960, "y": 540}})");
    CHECK(lines[1] == R"(2. {"wait": 50})");
}

// (앱으로서 설명) 단계를 고르면 입력 칸이 편집 형식으로 채워진다.
TEST_CASE("SequenceEditorModel select fills the inputs in the editing format") {
    SequenceEditorModel editor;
    editor.set_steps(json::parse(R"([{"goto": {"x": 10, "y": 20}}, {"keyboard_string": {"text": "abc", "interval_ms": 80, "layout": "ko_2set"}}, {"release": null}, {"click": 2}])"));
    editor.select(0);
    CHECK(editor.command == "goto");
    CHECK(editor.argument == "10,20");
    editor.select(1);
    CHECK(editor.command == "keyboard_string");
    CHECK(editor.argument == "abc");
    CHECK(editor.layout == "ko_2set");
    editor.select(2);
    CHECK(editor.command == "release");
    CHECK(editor.argument.empty());
    editor.select(3);
    CHECK(editor.argument == "2");
}

// (앱으로서 설명) 교체는 선택한 단계만 바꾸고 선택을 유지한다.
TEST_CASE("SequenceEditorModel replace changes the selected step and keeps the selection") {
    SequenceEditorModel editor;
    editor.add(true);
    CHECK(editor.steps().empty());
    editor.add();
    CHECK(editor.selected() == -1);
    editor.select(0);
    editor.argument = "1,1";
    editor.add(true);
    CHECK(editor.steps()[0] == json{{"goto", {{"x", 1}, {"y", 1}}}});
    CHECK(editor.selected() == 0);
}

// (앱으로서 설명) 인자가 틀리면 단계 목록을 바꾸지 않는다.
TEST_CASE("SequenceEditorModel keeps steps unchanged when the argument is invalid") {
    SequenceEditorModel editor;
    editor.argument = "oops";
    CHECK_THROWS_AS(editor.add(), InputError);
    CHECK(editor.steps().empty());
}

// (앱으로서 설명) 선택한 단계를 위아래로 옮기거나 지운다.
TEST_CASE("SequenceEditorModel moves and removes the selected step") {
    SequenceEditorModel editor;
    editor.set_steps(json::parse(R"([{"wait": 1}, {"wait": 2}, {"wait": 3}])"));
    editor.select(0);
    editor.move(-1);
    CHECK(editor.selected() == 0);
    editor.move(1);
    CHECK(editor.selected() == 1);
    CHECK(editor.steps()[1] == json{{"wait", 1}});
    editor.remove();
    CHECK(editor.selected() == -1);
    CHECK(editor.steps() == json::parse(R"([{"wait": 2}, {"wait": 3}])"));
    editor.remove();
    CHECK(editor.steps().size() == 2);
}

// (앱으로서 설명) 기본 검사는 동작 사이에 wait 가 있어야 한다(입력이 너무 빨리 몰리지 않게).
TEST_CASE("SequenceEditorModel default check requires a wait between actions") {
    SequenceEditorModel editor;
    editor.set_steps(json::parse(R"([{"goto": {"x": 1, "y": 1}}, {"click": 1}])"));
    CHECK_THROWS(editor.checked());
    editor.set_steps(json::parse(R"([{"goto": {"x": 1, "y": 1}}, {"wait": 35}, {"click": 1}])"));
    CHECK_NOTHROW(editor.checked());
}

// (앱으로서 설명) 새 단계 목록이 검사에 실패하면 지금 목록을 유지한다.
TEST_CASE("SequenceEditorModel replace_steps keeps the current steps when the new ones fail the check") {
    SequenceEditorModel editor;
    editor.set_steps(json::parse(R"([{"wait": 5}])"));
    CHECK_THROWS(editor.replace_steps(json::parse(R"([{"goto": {"x": 5000, "y": 1}}])")));
    CHECK(editor.steps() == json::parse(R"([{"wait": 5}])"));
    editor.replace_steps(json::parse(R"([{"keyboard": "a"}])"));
    CHECK(editor.steps() == json::parse(R"([{"keyboard": "a"}])"));
}

// (앱으로서 설명) 도움말이 goto 의 특수 지점 이름(inward 등)을 알려 준다.
TEST_CASE("SequenceEditorModel help text names the extra goto points") {
    SequenceEditorModel plain;
    SequenceEditorModel named({}, {"inward"});
    CHECK(plain.help_text().rfind("goto: x,y | wait: ms", 0) == 0);
    CHECK(named.help_text().rfind("goto: x,y 또는 inward | wait: ms", 0) == 0);
}

// (앱으로서 설명) 기본 전투 입력 설정과 조준이 결합된 공격(대기 없음)을 통과시킨다.
TEST_CASE("validate_battle_inputs accepts the default settings and joined attack without waits") {
    json data = default_battle_inputs();
    CHECK_NOTHROW(validate_battle_inputs(data));
    data["targets"][0]["attack"] = json::parse(R"([{"keyboard": "e"}])");
    data["targets"][0]["return"] = json::parse(R"([{"keyboard": "3"}])");
    CHECK_NOTHROW(validate_battle_inputs(data));
}

// (앱으로서 설명) 전투 입력 검증 오류 문구가 Python BattleInputs.validate 와 같다.
TEST_CASE("validate_battle_inputs reports the same messages as Python BattleInputs.validate") {
    auto message = [](auto mutate) {
        json data = default_battle_inputs();
        mutate(data);
        return error_of([&] { validate_battle_inputs(data); });
    };
    CHECK(message([](json& d) { d["targets"][1]["lead_px"] = 2201; }) == "2번째 대상 조준 거리은 0~2200 사이 정수여야 합니다.");
    CHECK(message([](json& d) { d["targets"][0]["pan_ms"] = true; }) == "1번째 대상 화살표 시간은 1~3600000 사이 정수여야 합니다.");
    CHECK(message([](json& d) { d["targets"][2]["attack"] = json::parse(R"([{"wait": 10}])"); }) ==
          "3번째 대상의 공격 입력을 추가하세요.");
    CHECK(message([](json& d) { d["retreat_gap_ms"] = -1; }) == "퇴각 확인 간격은 0~3600000ms 사이 정수여야 합니다.");
    CHECK(message([](json& d) { d["targets"].erase(2); }) == "첫 번째부터 세 번째까지 대상 설정이 필요합니다.");
    CHECK(message([](json& d) { d["start"].push_back(json{{"click", 1}}); }) ==
          "step 7: explicit wait required between HID actions");
}

// (앱으로서 설명) 미리보기 이미지는 비율을 지켜 줄이기만 하고 키우지 않는다.
TEST_CASE("fit_within shrinks keeping the aspect ratio and never enlarges") {
    CHECK(fit_within(1280, 720, 960, 540) == std::pair{960, 540});
    CHECK(fit_within(640, 360, 960, 540) == std::pair{640, 360});
    CHECK(fit_within(1280, 720, 400, 1000) == std::pair{400, 225});
    CHECK(fit_within(0, 720, 400, 400) == std::pair{0, 0});
}

// (앱으로서 설명) 미리보기 JPEG 를 RGBA(텍스처용)로 디코딩하고 깨진 데이터는 거부한다.
TEST_CASE("decode_jpeg_rgba decodes a JPEG to RGBA and rejects garbage") {
    cv::Mat image(36, 64, CV_8UC3, cv::Scalar(0, 0, 255));
    std::vector<std::uint8_t> encoded;
    REQUIRE(cv::imencode(".jpg", image, encoded));
    auto decoded = decode_jpeg_rgba(pi::msg::make_bytes(encoded));
    REQUIRE(decoded);
    CHECK(decoded->width == 64);
    CHECK(decoded->height == 36);
    REQUIRE(decoded->pixels.size() == 64u * 36u * 4u);
    CHECK(decoded->pixels[0] > 200);   // R (BGR 의 빨강이 RGBA 첫 바이트로)
    CHECK(decoded->pixels[2] < 50);    // B
    CHECK(decoded->pixels[3] == 255);  // A
    CHECK_FALSE(decode_jpeg_rgba(pi::msg::make_bytes({1, 2, 3})));
    CHECK_FALSE(decode_jpeg_rgba(nullptr));
}
