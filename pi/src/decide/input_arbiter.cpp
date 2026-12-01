/*
 * [파일 개요] src/decide/input_arbiter.cpp
 * (앱으로서 설명) 수동 시퀀스 실행 전 검사(check_run)와 결과 배달(deliver)의 구현이다.
 *   검사 순서와 오류 문구는 Python 판(legacy/pi_app/decision.py run_sequence)과 같게 유지한다. UI 테스트가 문구를 비교한다.
 */
// 입력 소유권 구현입니다(input_arbiter.hpp 설명 참고).
#include "decide/input_arbiter.hpp"

#include "common/sequence.hpp"
#include "decide/errors.hpp"

namespace pi::decide {

/*
 * (앱으로서 설명) check_run 은 위에서부터 하나라도 걸리면 DecisionError 를 던져 실행을 거부한다.
 *   마지막으로 시퀀스 JSON 을 끝까지 검증(validate_sequence)한 뒤, 실제로 쓰는 장치(마우스/키보드)의 BLE 구독만 요구한다.
 *   반환값은 지터(대기를 무작위로 조금 늘리기)를 쓸지 여부: 전투 입력이거나 지금 전투 중이면 지터를 끈다.
 * (개발지식을 위한 설명) Guard clause(조기 반환/예외) 패턴: 실패 조건을 위에 나열해 정상 흐름을 맨 아래 한 줄로 만든다.
 *   "실행 전에 전부 검증한다"는 설계 원칙: 첫 입력을 보내기 전에 시퀀스 전체가 유효한지 확인한다.
 */
bool InputArbiter::check_run(const RunConditions& c, const nlohmann::json& steps, bool battle) const {
    if (c.closing) throw DecisionError("종료 중입니다.");
    if (c.rejection_paused) throw DecisionError("게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.");
    if (c.corner_active) throw DecisionError("좌상단 보정을 완료하거나 취소하세요.");
    if (c.hunter_enabled && !battle) throw DecisionError("자동 우클릭을 먼저 끄세요.");
    // 다른 입력이 실행 중인지는 여기서 보지 않는다. 우선순위로 선점할 수 있어 admit 이 따로 정한다.
    if (!c.ble.running) throw DecisionError("블루투스 연결을 먼저 시작하세요.");
    std::vector<common::CompiledStep> compiled;  // (언어/문법 설명) std::vector<T>: 크기가 바뀌는 연속 메모리 배열. common::CompiledStep 은 검증·변환된 입력 단계 하나.
    // (언어/문법 설명) try/catch 로 common 계층의 std::invalid_argument 를 잡아 판단 계층의 DecisionError 로 "번역"한다(같은 문구 유지).
    try {
        compiled = common::validate_sequence(steps, common::kDesktopWidth, common::kDesktopHeight);
    } catch (const std::invalid_argument& error) {
        throw DecisionError(error.what());
    }
    // 마우스·키보드 보고서 중 실제로 쓰는 쪽의 BLE 구독만 요구한다.
    if (common::needs_mouse(compiled) && !c.ble.absolute_mouse) throw DecisionError("BLE 마우스 연결 대기 중입니다.");
    if (common::needs_keyboard(compiled) && !c.ble.keyboard) throw DecisionError("BLE 키보드 연결 대기 중입니다.");
    return !(battle || c.world_battle);  // (언어/문법 설명) !(a || b) 는 "전투 입력도 아니고 전투 중도 아니면 true" = 지터 사용.
}

Admission InputArbiter::admit(int priority) const {
    if (!active) return Admission::Now;
    if (priority <= active->priority) return Admission::Rejected;
    if (pending && priority <= pending->priority) return Admission::Rejected;
    return Admission::AfterCancel;
}

/*
 * (앱으로서 설명) deliver 는 HID 가 보낸 SequenceFinished 의 결과를 manual 칸에 넣는다.
 *   칸이 비었거나, id 가 다르거나(다른 주인의 결과), 이미 결과가 있으면 false 를 돌려 무시한다.
 * (개발지식을 위한 설명) 멱등·방어적 처리: 같은 결과가 두 번 와도 한 번만 반영된다.
 */
bool InputArbiter::deliver(std::int64_t id, const msg::SequenceResult& result) {
    if (!manual || manual->id != id || manual->result) return false;
    manual->result = result;
    return true;
}

}  // namespace pi::decide
