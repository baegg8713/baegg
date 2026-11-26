// 전투 입력 설정(시작·대상 3개·퇴각 시퀀스)과 실행 직전 조립 함수입니다.
// 원본: legacy/pi_app/battle_inputs.py. 파일(battle_inputs.json) 형식은 Python 판과 같고, 저장은 저장 adapter 가 한다.
// 좌표는 모두 노트북 데스크톱 픽셀(1920×1080)이다.
#pragma once

#include <nlohmann/json.hpp>

#include "messages/common.hpp"

namespace pi::decide {

using Json = nlohmann::json;

// inward_point 는 내 방향(3·6·9·12시)별로 전투 시작 때 우클릭할 데스크톱 좌표입니다.
// 내 캐릭터 화면 위치 (960,540) 에서 전장 안쪽으로 200px 떨어진 점이라 방향마다 달라야 한다. 모르는 방향이면 DecisionError.
msg::PointI inward_point(int direction);

// default_battle_inputs 는 기본 설정 JSON 입니다(Python BattleInputs.__init__ 의 data).
// 파일이 없거나 깨져도 전투가 돌아가게 기본값을 한 곳에서 만든다.
Json default_battle_inputs();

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
Json at_aim(const Json& steps, const msg::PointI& point);

// join_steps 는 두 시퀀스를 이어 붙이고 경계에 wait 가 없으면 35ms 간격을 끼웁니다.
// 앞 시퀀스의 마지막 뗌과 뒤 시퀀스의 첫 입력이 붙어 게임이 놓치지 않게 한다. first 는 비어 있지 않다고 가정한다.
Json join_steps(const Json& first, const Json& second);

// validate_battle_inputs 는 설정 전체를 실제 실행 형태로 조립해 시퀀스 검증을 통과하는지 확인합니다. 실패는 DecisionError.
// 시퀀스 단독이 아니라 at_aim·join_steps 로 결합한 결과를 검증해야 실행 때 처음 실패하는 일이 없다.
void validate_battle_inputs(const Json& data);

// BattleInputs 는 지금 쓰는 전투 입력 설정 한 벌입니다.
// BattleCamera 가 매 입력 때 data 를 다시 읽으므로, 저장 즉시 진행 중 전투의 다음 입력부터 반영된다.
class BattleInputs {
public:
    // BattleInputs 는 기본 설정으로 시작합니다.
    // 설정 파일을 받기 전이나 읽기에 실패해도 전투 입력이 돌아가게 기본값을 먼저 채운다.
    BattleInputs() : data(default_battle_inputs()) {}
    Json data;
};

}  // namespace pi::decide
