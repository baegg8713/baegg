/*
 * [파일 개요] src/common/sequence.hpp — "시퀀스"(HID 입력 단계 목록) 검증과 인코딩 규칙
 *
 * (앱으로서 설명)
 *   이 앱의 모든 키보드·마우스 입력은 JSON "시퀀스" 로 표현된다. 예(포만감.json):
 *     [{"keyboard":"esc"}, {"wait":2000}, {"goto":{"x":960,"y":540}}, {"wait":100}, {"click":2}]
 *   사용자 시퀀스(시퀀스 탭), 포만감 회복, 사냥 우클릭, 전투 공격·퇴각이 모두 이 형식이다.
 *   validate_sequence 가 JSON 을 검사해 실행용 CompiledStep 목록으로 바꾸고, HidWorker 가 그것을 BLE 보고서로 보낸다.
 *
 * (개발지식을 위한 설명)
 *   - "실행 전에 전부 검증(validate-then-execute)": 10번째 단계에 오류가 있는데 1~9단계 입력이 이미 나가 버리는 사고를 막는다.
 *   - 판단 계층(제출 전)과 HID adapter(실행 전)가 같은 함수를 쓰므로 규칙이 한 곳에만 있다.
 *   - 컴파일(compile) 단계: 문자열 키 이름 → USB HID usage 번호, 시퀀스 버튼 번호 → HID 비트로 미리 바꿔 실행 중 계산을 없앤다.
 *
 * (언어/문법 설명)
 *   예외 클래스 상속(struct SequenceError : std::invalid_argument), 상속 생성자(using Base::Base), 기본 인자, enum class 가 쓰인다.
 */
// 시퀀스(HID 입력 단계 목록) 검증·인코딩입니다. 부작용이 없는 순수 함수만 둡니다.
// 판단 계층(제출 전 검사)과 HID adapter(실행 전 컴파일)가 같은 규칙을 쓰게 하려고 common 에 한 벌만 둡니다.
// Python 판에서는 hid_sequence.validate_sequence 와 C++ parse_steps 가 같은 규칙을 두 번 구현하고 있었다.
// 원본: legacy/hid_sequence.py(validate_sequence, _parse_combo, _encode_ascii_char, _ko_strokes), legacy/native/hid_worker.cpp(parse_steps).
#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace pi::common {

using Json = nlohmann::json;

// 노트북 화면 크기(데스크톱 픽셀)입니다.
// HID 절대 좌표 변환의 기준이고, 모든 goto 좌표가 이 범위 안이어야 합니다(README: 단일 모니터 1920×1080, 배율 100%).
inline constexpr int kDesktopWidth = 1920;
inline constexpr int kDesktopHeight = 1080;

// 키·마우스 버튼 누름 유지 시간과 뗀 뒤 쉬는 시간(ms)입니다.
// 너무 짧으면 게임이 입력을 놓쳐서 고정 유지 시간을 둡니다(hid_sequence.py 와 같은 값).
inline constexpr int kKeyPulseMs = 100;
inline constexpr int kMousePulseMs = 120;
inline constexpr int kReleaseGapMs = 35;

// SequenceError 는 시퀀스가 규칙에 맞지 않을 때의 예외입니다. 메시지는 Python 과 같은 영어 문장이다.
// (언어/문법 설명) struct 의 기본 상속은 public 이다. using std::invalid_argument::invalid_argument; 는 부모의 생성자(문자열 메시지를 받는)를 그대로 물려받는 "상속 생성자" 문법이다.
// (개발지식을 위한 설명) 전용 예외 타입을 두면 호출자가 catch (const SequenceError&) 로 "사용자 입력 오류" 만 골라 잡을 수 있다.
struct SequenceError : std::invalid_argument {
    using std::invalid_argument::invalid_argument;
};

// (앱으로서 설명) 시퀀스 명령 종류. Goto=마우스 절대 이동, Wait=대기, Click=누르고 떼기, Keyboard=키 조합 한 번, KeyboardString=문자열 타이핑,
// (앱으로서 설명) KeyDown/KeyUp·MouseDown/MouseUp=누른 채 유지/떼기, Release=눌린 것 모두 떼기.
enum class StepKind { Goto, Wait, Click, Keyboard, KeyboardString, KeyDown, KeyUp, MouseDown, MouseUp, Release };

// (앱으로서 설명) HID 키보드 보고서 형식: 첫 바이트=수정키 비트(Ctrl=1, Shift=2, Alt=4, Win=8), 그 뒤 최대 6개 키 usage. 그래서 keys 는 최대 6개.
// KeyCombo 는 키보드 보고서 하나에 담을 조합(수정키 비트 + 일반 키 usage 최대 6개)입니다.
struct KeyCombo {
    std::uint8_t modifiers = 0;
    std::vector<std::uint8_t> keys;
    bool operator==(const KeyCombo&) const = default;
};

// CompiledStep 은 검증을 통과해 실행용 값으로 바꾼 단계 하나입니다.
// 실행 중에 다시 검사하지 않도록 좌표·usage·버튼 비트로 미리 변환해 둡니다.
struct CompiledStep {
    StepKind kind = StepKind::Wait;
    std::string name;                         // 원래 명령 이름(결과 기록용)
    int x = 0, y = 0;                         // Goto (desktop)
    int wait_ms = 0;                          // Wait
    std::uint8_t button_bits = 0;             // Click·MouseDown·MouseUp: HID 비트(1=왼쪽, 2=오른쪽, 4=가운데)
    KeyCombo combo;                           // Keyboard·KeyDown·KeyUp
    std::vector<std::vector<KeyCombo>> text;  // KeyboardString: 글자마다 타건 목록
    int interval_ms = 0;                      // KeyboardString 글자 사이
    std::string layout;                       // KeyboardString: "us" | "ko_2set"
};

/*
 * (앱으로서 설명) 이 앱의 입력 안전장치 핵심. DecisionEngine::run_sequence·Hunter·BattleCamera 가 제출 전에, HidAdapter::on_submit 이 실행 전에 부른다.
 * (개발지식을 위한 설명) require_wait=true 면 동작과 동작 사이에 wait 가 꼭 있어야 한다. 사람이 만든 시퀀스가 너무 빠른 입력을 보내지 않게 하는 규칙이다.
 * (언어/문법 설명) 기본 인자(width = kDesktopWidth …)는 선언(헤더)에만 쓰고 정의(.cpp)에는 다시 쓰지 않는다.
 */
// validate_sequence 는 시퀀스 JSON 전체를 검증해 CompiledStep 목록으로 바꿉니다. 규칙에 어긋나면 SequenceError.
// 중간에 실패해 입력이 반쯤 나가는 일을 막으려고 첫 입력 전에 끝까지 검사한다.
// 규칙(hid_sequence.validate_sequence 와 같다): 1..10000 단계, 단계마다 명령 하나, require_wait 면 동작 사이 wait 필수,
// goto 는 0 ≤ x < width·0 ≤ y < height 정수, 버튼은 1=오른쪽·2=왼쪽·3=가운데(또는 이름)이고 앞에 goto 필요,
// wait 1..3600000ms, keyboard_string 은 text 1..2000자·interval_ms·layout(us|ko_2set).
std::vector<CompiledStep> validate_sequence(const Json& sequence, int width = kDesktopWidth,
                                            int height = kDesktopHeight, bool require_wait = true);

// parse_combo 는 'ctrl+shift+a' 같은 조합 문자열을 KeyCombo 로 바꿉니다. 모르는 키면 SequenceError.
KeyCombo parse_combo(const std::string& text);

// TypingPlan 은 typing_steps 의 결과입니다(보낼 시퀀스와, 다 친 뒤 노트북 입력 모드가 한글인지).
// 호출자(휴대폰 패널)가 노트북 입력 모드 추정값을 이어서 쓰도록 끝난 모드를 함께 돌려준다.
struct TypingPlan {
    Json steps;
    bool korean = false;
};

// typing_steps 는 문자열을 지금 노트북 입력 모드(korean)에서 그대로 찍히도록 keyboard_string 단계로 나누고,
// 한글·영문 글자가 바뀌는 곳에만 한/영(hangul) 키를 끼웁니다. 비어 있으면 SequenceError.
// HID 는 글자가 아니라 키 위치를 보내서, 노트북 IME 가 한글 모드면 'g' 가 'ㅎ' 으로 바뀐다. 숫자·기호는 두 모드에서 같아 모드를 바꾸지 않는다.
TypingPlan typing_steps(const std::string& text, bool korean, int interval_ms);

// needs_mouse·needs_keyboard 는 시퀀스가 마우스·키보드 보고서를 쓰는지 돌려줍니다.
// 쓰는 쪽의 BLE 구독만 요구하려고 존재합니다(Python run_sequence).
bool needs_mouse(const std::vector<CompiledStep>& steps);
bool needs_keyboard(const std::vector<CompiledStep>& steps);

// (앱으로서 설명) BLE 절대좌표 마우스는 0..32767 범위로 위치를 보낸다. 예: x=1919 → 32767, x=0 → 0. HidWorker 가 보고서를 만들 때 쓴다.
// absolute_report 는 데스크톱 좌표를 HID 절대 좌표(0..32767)로 바꿉니다: 픽셀 × 32767 / (크기 − 1), 반올림.
std::uint16_t absolute_axis(int pixel, int size);

}  // namespace pi::common
