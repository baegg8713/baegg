// 전투 입력 설정의 화면 쪽 검사입니다(Python battle_inputs.BattleInputs.validate 와 같은 규칙).
// 편집기의 '검사' 버튼이 판단 계층에 묻지 않고 바로 결과를 보여 주게 하려고 UI 에 한 벌 둡니다.
// 저장할 때의 최종 검증은 판단 계층(SaveBattleInputs 처리)이 한다. 둘의 규칙이 어긋나면 저장 단계에서 거절된다.
#pragma once

#include <string>
#include <utility>

#include <nlohmann/json.hpp>

namespace pi::ui {

// kInwardPoint3 은 검사할 때 시작 시퀀스의 'inward' 를 대신하는 좌표입니다(3시 방향 안쪽 점, desktop 픽셀).
// Python validate 가 임의 방향 3시(760,540)로 해석해 보던 것과 같다.
inline constexpr std::pair<int, int> kInwardPoint3 = {760, 540};

// kBattleTargetsShown 은 편집기에 보이는 대상 수입니다.
// 설정에는 대상 3개가 있어야 하지만 판단이 상대 두 부대 전투만 진행하므로 앞의 2개만 화면에 내놓는다(Python 과 같다).
inline constexpr int kBattleTargetsShown = 2;

// validate_battle_inputs 는 전투 입력 설정 전체를 실행 형태로 조립해 검사합니다. 실패하면 예외(한국어 메시지 또는 시퀀스 오류).
// 시퀀스 단독이 아니라 공격+조준 이동·공격+복귀를 결합한 결과를 검사해야 실행 때 처음 실패하는 일이 없다.
void validate_battle_inputs(const nlohmann::json& data);

}  // namespace pi::ui
