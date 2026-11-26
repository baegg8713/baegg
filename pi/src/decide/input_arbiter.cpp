// 입력 소유권 구현입니다(input_arbiter.hpp 설명 참고).
#include "decide/input_arbiter.hpp"

#include "common/sequence.hpp"
#include "decide/errors.hpp"

namespace pi::decide {

bool InputArbiter::check_run(const RunConditions& c, const nlohmann::json& steps, bool battle) const {
    if (c.closing) throw DecisionError("종료 중입니다.");
    if (c.rejection_paused) throw DecisionError("게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.");
    if (c.corner_active) throw DecisionError("좌상단 보정을 완료하거나 취소하세요.");
    if (c.hunter_enabled && !battle) throw DecisionError("자동 우클릭을 먼저 끄세요.");
    if (c.hunter_running) throw DecisionError("자동 입력 중단 완료를 기다리세요.");
    if (manual_running()) throw DecisionError("다른 시퀀스 실행 중입니다.");
    if (!c.ble.running) throw DecisionError("블루투스 연결을 먼저 시작하세요.");
    std::vector<common::CompiledStep> compiled;
    try {
        compiled = common::validate_sequence(steps, common::kDesktopWidth, common::kDesktopHeight);
    } catch (const std::invalid_argument& error) {
        throw DecisionError(error.what());
    }
    // 마우스·키보드 보고서 중 실제로 쓰는 쪽의 BLE 구독만 요구한다.
    if (common::needs_mouse(compiled) && !c.ble.absolute_mouse) throw DecisionError("BLE 마우스 연결 대기 중입니다.");
    if (common::needs_keyboard(compiled) && !c.ble.keyboard) throw DecisionError("BLE 키보드 연결 대기 중입니다.");
    return !(battle || c.world_battle);
}

bool InputArbiter::deliver(std::int64_t id, const msg::SequenceResult& result) {
    if (!manual || manual->id != id || manual->result) return false;
    manual->result = result;
    return true;
}

}  // namespace pi::decide
