// common/sequence 의 검증·인코딩 테스트입니다.
// legacy/tests/test_hid_sequence.py 의 검증 부분과, tests/golden/sequence.py 가 만든 Python 결과와의 차분을 확인한다.
/*
 * [파일 개요] tests/common/test_sequence.cpp
 * (앱으로서 설명) 시퀀스(HID 입력 단계 JSON)는 판단 계층이 제출하기 전과 HID 가 실행하기 전 두 번 같은 함수
 *   validate_sequence 로 검증된다. 이 파일은 그 검증 규칙(좌표 범위, wait 필수, 버튼 번호 변환, 한글 두벌식 타건)을 확인한다.
 * (개발지식을 위한 설명) 두 종류의 테스트가 섞여 있다.
 *   1) 규칙 하나를 손으로 쓴 입력으로 확인하는 예시 테스트(위쪽 TEST_CASE 들).
 *   2) 골든 테스트(맨 아래): legacy Python 판이 만든 1000개 이상의 입력·기대 결과(tests/data/sequence/cases.json)를
 *      C++ 결과와 전부 비교한다. Python 에서 C++ 로 옮길 때 동작이 같음을 보장하는 회귀 테스트 기법이다.
 * (언어/문법 설명) R"(...)" 는 raw 문자열 리터럴이라 JSON 안의 큰따옴표를 이스케이프하지 않아도 된다.
 */
#include <catch2/catch_test_macros.hpp>

#include <fstream>
#include <sstream>
#include <string>

#include "common/sequence.hpp"

// (언어/문법 설명) using 선언: 긴 이름 pi::common::X 를 이 파일에서 X 로 짧게 쓰게 한다.
using pi::common::CompiledStep;
using pi::common::Json;
using pi::common::KeyCombo;
using pi::common::SequenceError;
using pi::common::StepKind;
using pi::common::validate_sequence;
using pi::common::parse_combo;
using pi::common::typing_steps;

namespace {

/*
 * (개발지식을 위한 설명) error_of 는 "예외로 실패를 알리는 함수"를 "문자열을 돌려주는 함수"로 바꾸는 테스트 helper 다.
 *   그래서 각 테스트가 CHECK(error_of(...) == "문구") 한 줄로 오류 문구까지 비교할 수 있다. 성공이면 빈 문자열이다.
 * (언어/문법 설명) 기본 인자(width = 1920 등)는 호출에서 생략하면 그 값이 쓰인다. catch (const SequenceError&) 는 참조로 받아 복사를 피한다.
 */
std::string error_of(const Json& sequence, int width = 1920, int height = 1080, bool require_wait = true) {
    try {
        validate_sequence(sequence, width, height, require_wait);
    } catch (const SequenceError& error) {
        return error.what();
    }
    return "";
}

Json combo_json(const KeyCombo& combo) { return Json::array({combo.modifiers, combo.keys}); }

// (개발지식을 위한 설명) 골든 비교를 위해 C++ 결과 구조체를 Python 이 저장한 JSON 모양으로 다시 변환한다(비교 형식을 맞추는 어댑터).
// Python golden 의 compiled 형식으로 바꾼다(tests/golden/sequence.py 주석).
Json to_golden(const std::vector<CompiledStep>& steps) {
    Json out = Json::array();
    for (const auto& step : steps) {
        Json arg;
        // (언어/문법 설명) enum class 에 대한 switch. 한 줄에 case 여러 개를 이어 쓰면 같은 처리로 떨어진다(fall-through).
        switch (step.kind) {
        case StepKind::Goto: arg = Json::array({step.x, step.y}); break;
        case StepKind::Wait: arg = step.wait_ms; break;
        case StepKind::Click: case StepKind::MouseDown: case StepKind::MouseUp: arg = step.button_bits; break;
        case StepKind::Keyboard: case StepKind::KeyDown: case StepKind::KeyUp: arg = combo_json(step.combo); break;
        // (언어/문법 설명) case 안에서 지역 변수를 선언하려면 { } 블록으로 감싸야 한다(다른 case 로 점프할 때 초기화를 건너뛰지 않게).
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

// (앱으로서 설명) 시퀀스 번호 1(오른쪽)/2(왼쪽)가 HID 비트(1=왼쪽, 2=오른쪽)로 바뀌는 곳을 확인한다. click 1 이 button_bits 2 가 된다.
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

// (앱으로서 설명) 첫 입력을 보내기 전에 전체를 검사하므로, 두 번째 단계 오류도 실행 전에 잡힌다("실행 전에 전부 검증" 원칙).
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

// (앱으로서 설명) JSON 의 true·1.0 은 숫자 1 과 같아 보여도 버튼으로 받지 않는다(Python 의 엄격한 타입 검사를 그대로 옮김).
TEST_CASE("buttons reject bool and float even when they equal a valid number") {
    CHECK(error_of(Json::parse(R"([{"goto":{"x":1,"y":1}},{"wait":1},{"click":true}])")) ==
          "step 2: button must be 1=right, 2=left, 3=middle");
    CHECK(error_of(Json::parse(R"([{"goto":{"x":1,"y":1}},{"wait":1},{"click":1.0}])")) ==
          "step 2: button must be 1=right, 2=left, 3=middle");
}

// (앱으로서 설명) 좌표는 0 이상 화면 크기 미만이어야 한다(1920 은 범위 밖, 1919 가 오른쪽 끝).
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

// (앱으로서 설명) "Ctrl + shift+A+a" 같은 키 조합 문자열을 수정키 비트와 HID 키 코드로 파싱한다. 대소문자·공백은 무시한다.
TEST_CASE("combos merge modifiers and drop duplicate keys") {
    const auto combo = pi::common::parse_combo(" Ctrl + shift+A+a ");
    CHECK(combo.modifiers == 3);
    CHECK(combo.keys == std::vector<std::uint8_t>{4});
    // (언어/문법 설명) CHECK_THROWS_AS(식, 예외타입) 은 식이 그 타입의 예외를 던지는지 확인한다.
    CHECK_THROWS_AS(pi::common::parse_combo("ctrl++a"), SequenceError);
    CHECK_THROWS_AS(pi::common::parse_combo("a+b+c+d+e+f+g"), SequenceError);
}

// (앱으로서 설명) 오류 문구까지 Python repr 형식과 같게 맞춰 두었다(사용자에게 같은 문구가 보이게).
TEST_CASE("unknown keys are quoted like Python repr") {
    CHECK(error_of(Json::parse(R"([{"keyboard":"it's"}])")) == "Unknown key \"it's\"");
    CHECK(error_of(Json::parse(R"([{"keyboard":"tab\\"}])")) == "Unknown key 'tab\\\\'");
}

// (앱으로서 설명) keyboard_string 의 ko_2set 은 한글 음절을 자모로 나누어 두벌식 자판 키로 친다.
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

// (앱으로서 설명) HID adapter 는 시퀀스가 쓰는 장치(마우스·키보드)의 BLE 구독만 요구한다. 그 판정 함수다.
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

// (앱으로서 설명) 절대좌표 마우스는 0..32767 논리 범위를 쓴다. 픽셀 × 32767 / (크기 − 1) 반올림 변환을 확인한다.
TEST_CASE("absolute axis maps the screen edges to the HID logical range") {
    CHECK(pi::common::absolute_axis(0, 1920) == 0);
    CHECK(pi::common::absolute_axis(1919, 1920) == 32767);
    CHECK(pi::common::absolute_axis(1079, 1080) == 32767);
    CHECK(pi::common::absolute_axis(960, 1920) == 16392);
}

// (앱으로서 설명) Python 판과 C++ 판의 검증 결과가 모든 골든 사례에서 같은지 확인한다(이식의 정확성 보증).
TEST_CASE("validate_sequence matches Python on every golden case") {
    // (개발지식을 위한 설명) PI_TEST_DATA 는 CMake 가 -D 로 넣는 매크로(tests/data 절대 경로)다. 어디서 실행해도 데이터 파일을 찾는다.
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
        // (개발지식을 위한 설명) 불일치가 나도 바로 멈추지 않고 세기만 하고, 처음 10개만 자세히 출력해 디버깅 정보를 남긴다.
        if (!same && ++mismatches <= 10) {
            // (언어/문법 설명) UNSCOPED_INFO 는 다음 단언(CHECK)이 실패할 때 함께 출력될 메시지를 쌓아 둔다. << 로 값을 이어 붙인다.
            UNSCOPED_INFO("case " << index << ": input=" << item["input"].dump().substr(0, 300)
                                  << "\n expected=" << (item.contains("error") ? item["error"].dump() : item["compiled"].dump().substr(0, 300))
                                  << "\n actual=" << (actual_error.empty() ? actual.dump().substr(0, 300) : actual_error));
        }
    }
    CHECK(mismatches == 0);
}

// (앱으로서 설명) 한글·영문이 섞인 문자열은 모드가 바뀌는 곳에만 한/영 키(오른쪽 Alt)를 끼우고, 끝난 모드를 돌려준다.
TEST_CASE("typing_steps toggles Hangul mode only where the script changes") {
    const auto plan = typing_steps("안녕 Hi 2", false, 30);
    CHECK(plan.steps == Json::parse(R"([
        {"keyboard": "hangul"}, {"wait": 30},
        {"keyboard_string": {"text": "안녕 ", "interval_ms": 30, "layout": "ko_2set"}}, {"wait": 30},
        {"keyboard": "hangul"}, {"wait": 30},
        {"keyboard_string": {"text": "Hi 2", "interval_ms": 30, "layout": "us"}}])"));
    CHECK_FALSE(plan.korean);
    validate_sequence(plan.steps);
    // 이미 한글 모드면 한/영 없이 친다. 두벌식 표에 없는 기호는 같은 모드에서 us 배열로 보낸다.
    const auto korean = typing_steps("가@1", true, 20);
    CHECK(korean.steps == Json::parse(R"([
        {"keyboard_string": {"text": "가", "interval_ms": 20, "layout": "ko_2set"}}, {"wait": 20},
        {"keyboard_string": {"text": "@", "interval_ms": 20, "layout": "us"}}, {"wait": 20},
        {"keyboard_string": {"text": "1", "interval_ms": 20, "layout": "ko_2set"}}])"));
    CHECK(korean.korean);
    validate_sequence(korean.steps);
    CHECK_THROWS_AS(typing_steps("", false, 30), SequenceError);
}

// (앱으로서 설명) 휴대폰 가상 키보드의 특수키와 오른쪽 수정키(한/영 = 오른쪽 Alt, 한자 = 오른쪽 Ctrl)도 키 이름으로 보낼 수 있다.
TEST_CASE("special keys and right-hand modifiers parse") {
    CHECK(parse_combo("hangul").modifiers == 0x40);
    CHECK(parse_combo("hanja").modifiers == 0x10);
    CHECK(parse_combo("ctrl+shift+esc").modifiers == 3);
    for (const char* name : {"insert", "capslock", "printscreen", "scrolllock", "pause", "numlock", "menu", "kp0", "kpenter"})
        CHECK(parse_combo(name).keys.size() == 1);
}
