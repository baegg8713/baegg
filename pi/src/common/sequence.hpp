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
struct SequenceError : std::invalid_argument {
    using std::invalid_argument::invalid_argument;
};

enum class StepKind { Goto, Wait, Click, Keyboard, KeyboardString, KeyDown, KeyUp, MouseDown, MouseUp, Release };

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

// validate_sequence 는 시퀀스 JSON 전체를 검증해 CompiledStep 목록으로 바꿉니다. 규칙에 어긋나면 SequenceError.
// 중간에 실패해 입력이 반쯤 나가는 일을 막으려고 첫 입력 전에 끝까지 검사한다.
// 규칙(hid_sequence.validate_sequence 와 같다): 1..10000 단계, 단계마다 명령 하나, require_wait 면 동작 사이 wait 필수,
// goto 는 0 ≤ x < width·0 ≤ y < height 정수, 버튼은 1=오른쪽·2=왼쪽·3=가운데(또는 이름)이고 앞에 goto 필요,
// wait 1..3600000ms, keyboard_string 은 text 1..2000자·interval_ms·layout(us|ko_2set).
std::vector<CompiledStep> validate_sequence(const Json& sequence, int width = kDesktopWidth,
                                            int height = kDesktopHeight, bool require_wait = true);

// parse_combo 는 'ctrl+shift+a' 같은 조합 문자열을 KeyCombo 로 바꿉니다. 모르는 키면 SequenceError.
KeyCombo parse_combo(const std::string& text);

// needs_mouse·needs_keyboard 는 시퀀스가 마우스·키보드 보고서를 쓰는지 돌려줍니다.
// 쓰는 쪽의 BLE 구독만 요구하려고 존재합니다(Python run_sequence).
bool needs_mouse(const std::vector<CompiledStep>& steps);
bool needs_keyboard(const std::vector<CompiledStep>& steps);

// absolute_report 는 데스크톱 좌표를 HID 절대 좌표(0..32767)로 바꿉니다: 픽셀 × 32767 / (크기 − 1), 반올림.
std::uint16_t absolute_axis(int pixel, int size);

}  // namespace pi::common
