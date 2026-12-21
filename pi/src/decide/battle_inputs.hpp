/*
 * [파일 개요] src/decide/battle_inputs.hpp
 * (앱으로서 설명) 전투 입력 설정 파일(~/.config/pi-packet/battle_inputs.json)의 모양과, 실행 직전에 시퀀스를 조립하는 함수들이다.
 *   설정 한 벌 = 시작 시퀀스(start) + 대상 3개(targets: 공격 attack·시점 복귀 return·조준 거리 lead_px·화살표 시간 pan_ms)
 *   + 퇴각 3단계(retreat: open·click·confirm) + 퇴각 확인 간격(retreat_gap_ms).
 *   전투가 시작되면 BattleCamera 가 이 설정을 읽어 "시작 → 대상마다 조준·공격 → 퇴각" 순서로 HID 시퀀스를 만든다.
 *   사용자는 UI 의 전투 입력 탭에서 고치고, SaveBattleInputs → 판단 계층 검증 → SaveConfig → 저장 adapter 순서로 저장된다.
 * (개발지식을 위한 설명) 설정을 "데이터(JSON)"로 두고 실행 직전에 조합(resolve_start·at_aim·join_steps)하는 방식이다.
 *   저장 형식에는 전투마다 바뀌는 값(내 방향, 조준점)을 넣지 않고 자리표시자("inward")만 둔 뒤 실행 때 채운다.
 */
// 전투 입력 설정(시작·대상 3개·퇴각 시퀀스)과 실행 직전 조립 함수입니다.
// 원본: legacy/pi_app/battle_inputs.py. 파일(battle_inputs.json) 형식은 Python 판과 같고, 저장은 저장 adapter 가 한다.
// 좌표는 모두 노트북 데스크톱 픽셀(1920×1080)이다.
#pragma once

#include <nlohmann/json.hpp>

#include "common/battle_color.hpp"
#include "messages/common.hpp"
#include "messages/frame.hpp"

namespace pi::decide {

using Json = nlohmann::json;  // (언어/문법 설명) using 별칭: 긴 타입 이름 nlohmann::json 을 Json 으로 줄여 쓴다(typedef 의 현대식 표기).

// inward_point 는 내 방향(3·6·9·12시)별로 전투 시작 때 우클릭할 데스크톱 좌표입니다.
// 내 캐릭터 화면 위치 (960,540) 에서 전장 안쪽으로 200px 떨어진 점이라 방향마다 달라야 한다. 모르는 방향이면 DecisionError.
/*
 * (앱으로서 설명) 거상 전투에서 내 부대가 놓인 방향(시계 기준 3·6·9·12시)에 따라, 전장 안쪽을 향한 시작 우클릭 지점이 달라진다.
 *   방향은 영상 판독(미니맵 배치)으로 정해진다.
 * (언어/문법 설명) msg::PointI 는 정수 x,y 좌표 값 struct(messages/common.hpp).
 */
msg::PointI inward_point(int direction);

// default_battle_inputs 는 기본 설정 JSON 입니다(Python BattleInputs.__init__ 의 data).
// 파일이 없거나 깨져도 전투가 돌아가게 기본값을 한 곳에서 만든다.
Json default_battle_inputs();
Json opening_steps(int direction);
Json upgrade_battle_inputs(Json data);

// default_retreat 는 퇴각 3단계 기본 시퀀스입니다(open: Esc, click: 중앙 좌클릭, confirm: Enter).
// 단계마다 화면을 확인한 뒤 다음 단계를 보내야 해서 한 시퀀스로 합치지 않는다.
Json default_retreat();

// goto_step 은 {"goto": {"x": .., "y": ..}} 단계를 만듭니다.
// HID 시퀀스 형식의 철자를 한 곳에서 만들어 실수를 막는다.
Json goto_step(const msg::PointI& point);

// resolve_start 는 시작 시퀀스의 {"goto": "inward"} 단계를 내 방향의 좌표로 바꿉니다.
// 저장 형식은 방향과 무관하게 두고 전투마다 다른 내 위치를 실행 직전에 반영하려고 둔다.
Json resolve_start(const Json& steps, int direction);

// at_aim 은 조준 좌표로 이동하는 단계를 공격 시퀀스 앞에 붙입니다(공격이 wait 로 시작하지 않으면 35ms 간격을 끼운다).
// 게임이 옮긴 커서 위치를 반영한 뒤 입력을 받게 하려고 이동과 입력 사이에 간격을 둔다.
/*
 * (앱으로서 설명) 공격 시퀀스 앞에 "조준점으로 커서 이동(goto)"을 붙인다. 조준점은 BattleCamera 가 적 부대 체력바 위치로 계산한다.
 * (개발지식을 위한 설명) 입력 사이 간격(35ms)은 게임(Windows) 쪽이 이전 입력을 처리할 시간을 주는 타이밍 여유다.
 */
Json at_aim(const Json& steps, const msg::PointI& point);

// join_steps 는 두 시퀀스를 이어 붙이고 경계에 wait 가 없으면 35ms 간격을 끼웁니다.
// 앞 시퀀스의 마지막 뗌과 뒤 시퀀스의 첫 입력이 붙어 게임이 놓치지 않게 한다. first 는 비어 있지 않다고 가정한다.
Json join_steps(const Json& first, const Json& second);

// BattleView 는 전투 중 좌표 계산에 쓰는 설정값 묶음입니다(battle_inputs.json 최상위 값을 단위까지 바꾼 것).
// 화면 비율·몬스터 키·아군 기준점은 전투마다 달라 상수로 둘 수 없어 사용자가 앱에서 맞추고, BattleCamera 가 판단할 때마다 다시 읽는다.
struct BattleView {
    double scale_x = 0;           // 미니맵 1px 이 프레임 몇 px 인지(가로, viewport_scale_x)
    double scale_y = 0;           // 같은 값의 세로(viewport_scale_y)
    double margin = 0;            // 흰 사각형 안쪽 여유 비율 0~0.45(view_margin_pct / 100)
    double ally_center_px = 0;    // 아군 기준점을 맵 중앙 쪽으로 옮기는 거리(미니맵 px, ally_center_px)
    double hp_center_offset = 0;  // HP바 아래 끝 → 몬스터 중심(frame px, hp_offset_px 를 바꾼 값)
};

// battle_view 는 설정 JSON 에서 BattleView 를 읽습니다(없는 값은 기본값).
// 설정 키 이름과 단위 변환을 한 곳에 모아 BattleCamera·영상 정책이 같은 값을 쓰게 한다.
BattleView battle_view(const Json& data);

// color_detect_params 는 색상 식별 설정에서 판독 스레드가 쓰는 값만 골라 FramePolicy 용으로 바꿉니다.
// 해석 계층은 설정 파일 형식을 모르므로, 판독 단위(frame px)의 값만 메시지로 넘긴다.
msg::ColorDetectParams color_detect_params(const common::ColorSettings& settings);

// validate_battle_inputs 는 설정 전체를 실제 실행 형태로 조립해 시퀀스 검증을 통과하는지 확인합니다. 실패는 DecisionError.
// 시퀀스 단독이 아니라 at_aim·join_steps 로 결합한 결과를 검증해야 실행 때 처음 실패하는 일이 없다.
void validate_battle_inputs(const Json& data);

// BattleInputs 는 지금 쓰는 전투 입력 설정 한 벌입니다.
// BattleCamera 가 매 입력 때 data 를 다시 읽으므로, 저장 즉시 진행 중 전투의 다음 입력부터 반영된다.
/*
 * (앱으로서 설명) BattleInputs 는 지금 적용 중인 전투 입력 설정 한 벌을 들고 있다. 설정 파일을 받기 전엔 기본값이다.
 * (언어/문법 설명) 생성자의 ": data(...)" 는 멤버 초기화 목록. 본문 실행 전에 멤버를 그 값으로 바로 만든다.
 *   data 는 public 멤버라 BattleCamera·DecisionEngine 이 직접 읽고 바꾼다.
 */
class BattleInputs {
public:
    // BattleInputs 는 기본 설정으로 시작합니다.
    // 설정 파일을 받기 전이나 읽기에 실패해도 전투 입력이 돌아가게 기본값을 먼저 채운다.
    BattleInputs() : data(default_battle_inputs()) {}
    Json data;
};

}  // namespace pi::decide
