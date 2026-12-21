// 전투 모드(HP바 식별 / 색상 식별)와 색상 식별 모드 설정 표입니다(판단 계층·UI·휴대폰 패널 공용).
// 설정은 battle_inputs.json 의 battle_mode·color 에 들어 있고, 세 곳이 같은 목록·기본값·검사를 써야 한쪽에서 통과한 값이 다른 쪽에서 거절되지 않는다.
// 단위: 영상 px 는 판독 프레임(1280×720), 노트북 px 는 데스크톱(1920×1080), 미니맵 px 는 미니맵 ROI(219×110)다.
#pragma once

#include <array>
#include <string>

#include <nlohmann/json.hpp>

namespace pi::common {

// kBattleModeHp·kBattleModeColor 는 battle_inputs.json 의 battle_mode 값입니다.
// 파일에 사람이 읽는 문자열로 남겨, 모드를 바꾼 기록을 설정 파일만 보고도 알 수 있게 한다.
inline constexpr const char* kBattleModeHp = "hp";
inline constexpr const char* kBattleModeColor = "color";

// ColorFieldKind 는 설정 칸 하나의 값 종류입니다(정수·실수·켜기/끄기).
// UI·휴대폰이 칸 모양(숫자 입력·체크박스)을 이 값으로 정하고, 검사가 정수 여부를 이 값으로 본다.
enum class ColorFieldKind { Integer, Number, Toggle };

// ColorField 는 색상 식별 모드 설정 칸 하나(키·이름·단위·범위·기본값)입니다.
// 칸을 더할 때 이 표 한 줄만 고치면 UI·휴대폰 화면·검사·기본값이 함께 바뀌게 하려고 표로 둔다.
struct ColorField {
    const char* key;
    const char* label;
    const char* unit;       // 화면에 붙일 단위 문구(없으면 빈 문자열)
    const char* section;    // 화면에서 묶어 보일 구역 이름
    ColorFieldKind kind;
    double minimum;
    double maximum;
    double fallback;        // 기본값. Toggle 은 1=켜짐, 0=꺼짐
};

// kColorFields 는 색상 식별 모드의 모든 설정 칸입니다(화면에 보이는 순서).
// 기본값은 new_battel_logic.md §16 의 초기 실험값(마젠타 #FF00FF 기준 OpenCV HSV)이다. 실측 후 UI 에서 고친다.
//   Hue 최소가 최대보다 크면 179 에서 0 으로 넘어가는 범위(빨강 계열)로 본다.
inline constexpr std::array<ColorField, 26> kColorFields = {{
    {"h_min", "Hue 최소", "0~179", "색상 검출", ColorFieldKind::Integer, 0, 179, 140},
    {"h_max", "Hue 최대", "0~179", "색상 검출", ColorFieldKind::Integer, 0, 179, 160},
    {"s_min", "채도 최소", "0~255", "색상 검출", ColorFieldKind::Integer, 0, 255, 150},
    {"s_max", "채도 최대", "0~255", "색상 검출", ColorFieldKind::Integer, 0, 255, 255},
    {"v_min", "밝기 최소", "0~255", "색상 검출", ColorFieldKind::Integer, 0, 255, 130},
    {"v_max", "밝기 최대", "0~255", "색상 검출", ColorFieldKind::Integer, 0, 255, 255},
    {"open_px", "Opening 커널", "영상 px", "색상 검출", ColorFieldKind::Integer, 1, 15, 3},
    {"close_px", "Closing 커널", "영상 px", "색상 검출", ColorFieldKind::Integer, 1, 25, 5},
    {"min_area", "최소 검출 면적", "영상 px²", "색상 검출", ColorFieldKind::Integer, 1, 20000, 50},
    {"group_gap_px", "같은 부대로 묶는 간격", "영상 px", "부대 중심", ColorFieldKind::Integer, 0, 300, 30},
    {"density_px", "밀도 분석 반경", "영상 px", "부대 중심", ColorFieldKind::Integer, 3, 200, 25},
    {"assoc_px", "미니맵 부대 연관 반경", "미니맵 px", "부대 중심", ColorFieldKind::Number, 1, 40, 10},
    {"assoc_relaxed_px", "연관 실패 시 완화 반경", "미니맵 px", "부대 중심", ColorFieldKind::Number, 1, 80, 20},
    {"skin_dx", "몬스터 X 보정", "노트북 px", "조준", ColorFieldKind::Integer, -400, 400, 0},
    {"skin_dy", "몬스터 Y 보정", "노트북 px", "조준", ColorFieldKind::Integer, -400, 400, 0},
    {"ally_offset_px", "아군 중앙 보정 거리", "노트북 px", "조준", ColorFieldKind::Integer, 0, 1000, 0},
    {"phase_correlation", "배경 이동량 측정(Phase Correlation)", "", "카메라", ColorFieldKind::Toggle, 0, 1, 1},
    {"min_response", "이동량 측정 최소 신뢰도", "0~1", "카메라", ColorFieldKind::Number, 0, 1, 0.1},
    {"motion_gap_ms", "이동량 측정 끊김 허용 시간", "ms", "카메라", ColorFieldKind::Integer, 0, 3000, 500},
    {"border_match", "흰 사각형 테두리 매칭", "", "카메라", ColorFieldKind::Toggle, 0, 1, 1},
    {"border_min_score", "테두리 일치율 최소", "0~1", "카메라", ColorFieldKind::Number, 0.3, 1, 0.6},
    {"profile_learning", "패턴별 이동 시간 학습", "", "카메라", ColorFieldKind::Toggle, 0, 1, 1},
    {"learning_rate", "이동 시간 학습률", "0~1", "카메라", ColorFieldKind::Number, 0.01, 1, 0.2},
    {"max_extra_moves", "추가 이동 최대 횟수", "회", "카메라", ColorFieldKind::Integer, 0, 20, 3},
    {"settle_ms", "이동 후 안정화 시간", "ms", "카메라", ColorFieldKind::Integer, 0, 1000, 50},
    {"save_overlay", "조준 오버레이 이미지 저장", "", "진단", ColorFieldKind::Toggle, 0, 1, 1},
}};

// ColorSettings 는 색상 식별 모드 설정 한 벌을 이름 있는 값으로 읽은 것입니다.
// JSON 키 문자열을 계산 코드 곳곳에 흩지 않고, 읽기·기본값 처리를 color_settings 한 곳에 모으려고 둔다.
struct ColorSettings {
    int h_min = 140, h_max = 160, s_min = 150, s_max = 255, v_min = 130, v_max = 255;
    int open_px = 3, close_px = 5, min_area = 50;
    int group_gap_px = 30, density_px = 25;
    double assoc_px = 10;
    double assoc_relaxed_px = 20;
    int skin_dx = 0, skin_dy = 0, ally_offset_px = 0;
    bool phase_correlation = true;
    double min_response = 0.1;
    int motion_gap_ms = 500;
    bool border_match = true;
    double border_min_score = 0.6;
    bool profile_learning = true;
    double learning_rate = 0.2;
    int max_extra_moves = 3;
    int settle_ms = 50;
    bool save_overlay = true;
};

// default_color_json 은 kColorFields 의 기본값으로 만든 color 객체입니다.
// 설정 파일에 color 가 없을 때 채우는 값과 '기본값 복원' 버튼이 같은 값을 쓰게 한다.
nlohmann::json default_color_json();

// is_color_mode 는 전투 설정이 색상 식별 모드인지입니다(battle_mode 가 없거나 모르는 값이면 HP바 모드).
// 기존 설정 파일(모드 키 없음)이 지금처럼 HP바 모드로 돌아가게, 모르는 값은 안전한 기존 모드로 본다.
bool is_color_mode(const nlohmann::json& battle_data);

// color_settings 는 전투 설정의 color 객체를 읽습니다(없거나 형식이 틀린 칸은 기본값).
// 판단 계층이 매 판단마다 다시 읽어, 저장한 값이 진행 중 전투의 다음 판단부터 반영되게 한다.
ColorSettings color_settings(const nlohmann::json& battle_data);

// validate_color_settings 는 battle_mode 와 color 객체의 모든 칸을 kColorFields 범위로 검사합니다(틀리면 std::invalid_argument, 한국어 문구).
// 저장 전에 UI 와 판단 계층이 같은 규칙으로 막아, 판독 스레드가 잘못된 커널 크기 같은 값으로 예외를 내지 않게 한다.
void validate_color_settings(const nlohmann::json& battle_data);

}  // namespace pi::common
