/*
 * [파일 개요] src/decide/input_arbiter.hpp
 * (앱으로서 설명) 입력 중재기(InputArbiter). HID 실행기는 한 번에 시퀀스 하나만 돌리므로,
 *   수동 시퀀스(시퀀스 탭·미리보기)·필드 자동 사냥(Hunter)·전투 입력(BattleCamera) 중 동시에 하나만 실행되게 지킨다.
 *   수동과 전투 입력은 "manual 칸" 하나를 같이 쓰고, Hunter 는 manual 칸이 비어 있을 때만 tick 된다(decision_engine.cpp advance).
 * (개발지식을 위한 설명) 공유 자원(HID 장치)에 대한 소유권/상호배제를 락이 아니라 "상태 검사 + 칸(slot)"으로 표현한다.
 *   모든 코드가 엔진 스레드 한 곳에서 돌기 때문에 락 없이 순서 검사만으로 충분하다.
 */
// 입력 소유권 규칙입니다: 수동(+전투) 시퀀스 칸과 제출 id 발급, 수동 시퀀스 제출 전 검사.
// 원본: legacy/pi_app/decision.py run_sequence 와 manual_future. HID 실행기는 한 번에 하나만 실행하므로
// Manual·Hunter·Battle 중 하나만 실행 중이게 하고, 제출 id 와 SequenceFinished 를 짝짓는다.
#pragma once

#include <cstdint>
#include <optional>

#include <nlohmann/json.hpp>

#include "common/input_settings.hpp"
#include "decide/input_port.hpp"
#include "messages/hid.hpp"

namespace pi::decide {

// RunConditions 는 수동 시퀀스를 받아도 되는지 판단하는 지금 상태입니다(Python run_sequence 가 읽던 값).
// 부품 상태를 직접 읽지 않고 값으로 받아, 검사 순서를 엔진 없이 테스트할 수 있게 한다.
/*
 * (앱으로서 설명) RunConditions 는 "지금 수동 시퀀스를 실행해도 되나?"를 판단할 재료다.
 *   종료 중·거절 14 로 멈춤·좌표 보정 중·자동 사냥 켜짐/실행 중·BLE 상태·전투 중 여부.
 * (개발지식을 위한 설명) 판단에 필요한 값을 한 struct 로 모아 넘기면, 검사 함수가 순수 함수에 가까워져 테스트가 쉽다.
 */
struct RunConditions {
    bool closing = false;
    bool rejection_paused = false;
    bool corner_active = false;
    bool hunter_enabled = false;
    HidReadiness ble;
    bool world_battle = false;   // 전투 중이면 지터를 끈다(지연이 고정이어야 판독과 맞는다)
};

// ManualSlot 은 수동(또는 전투) 시퀀스 한 건입니다(Python manual_future).
// result 가 있으면 끝났고 아직 거두지 않은 것이다.
/*
 * (앱으로서 설명) ManualSlot 은 지금 manual 칸을 차지한 제출 한 건(id·주인·결과)이다.
 *   result 가 비어 있으면 아직 실행 중, 채워졌으면 끝났지만 다음 advance 에서 아직 거두지 않은 상태다.
 * (언어/문법 설명) std::optional<T>: 값이 "있거나 없거나"를 표현한다. if (opt) 로 확인하고 *opt 또는 opt-> 로 꺼낸다.
 */
struct ManualSlot {
    std::int64_t id = 0;
    msg::InputOwner owner = msg::InputOwner::Manual;
    std::optional<msg::SequenceResult> result;
};

// ActiveInput 은 HID 에 제출해 결과를 기다리는 입력입니다.
// 누가 HID 를 쓰고 있는지 알아야 높은 우선순위 요청이 그 입력만 골라 취소할 수 있다.
// priority 는 제출할 때의 입력 설정 값이다(common::InputSettings, 클수록 높다). 실행 중에 설정이 바뀌어도 그대로 둔다.
struct ActiveInput {
    std::int64_t id = 0;
    msg::InputOwner owner = msg::InputOwner::Manual;
    common::InputKind kind = common::InputKind::Manual;
    int priority = 0;
};

// PendingInput 은 낮은 우선순위 입력의 취소를 기다리는 높은 우선순위 입력입니다.
// 큐가 아니라 한 칸이다. 오래된 입력이 늦게 실행되지 않게 한 건만 두고, 더 높은 요청이 오면 바꾼다.
struct PendingInput {
    std::int64_t id = 0;
    msg::InputOwner owner = msg::InputOwner::Manual;
    common::InputKind kind = common::InputKind::Manual;
    int priority = 0;
    nlohmann::json steps;
    bool jitter = false;
    double queued_at = 0;   // monotonic
};

// Admission 은 새 입력 요청을 받을 수 있는지입니다.
// Now 는 바로 제출, AfterCancel 은 실행 중인 낮은 입력을 취소한 뒤 제출, Rejected 는 받지 않음(호출자가 다음 주기에 다시 판단)이다.
enum class Admission { Now, AfterCancel, Rejected };

// InputArbiter 는 수동 시퀀스 칸과 id 발급기를 들고 있습니다.
// 전투 입력도 Python 처럼 이 칸을 함께 차지해, 수동 입력·자동 사냥과 겹치지 않게 한다.
/*
 * (앱으로서 설명) InputArbiter 는 제출 id 발급기 + manual 칸이다. DecisionEngine 이 멤버 arbiter_ 로 하나 가진다.
 *   흐름: check_run(검사) → next_id → SubmitSequence 발행 → manual 칸에 기록 → SequenceFinished 가 오면 deliver → 다음 Tick 에 거둠.
 * (개발지식을 위한 설명) 단조 증가 id 는 늦게 도착한 결과를 엉뚱한 요청에 붙이지 않게 하는 가장 단순한 방법이다(세대 번호와 같은 발상).
 */
class InputArbiter {
public:
    // next_id 는 새 제출 id 입니다(1 부터, 겹치지 않는다).
    // 수동·사냥·전투 제출이 같은 번호 공간을 써야 SequenceFinished 를 주인에게 정확히 짝지을 수 있다.
    std::int64_t next_id() { return ++last_id_; }  // (언어/문법 설명) ++last_id_ 는 전위 증가: 먼저 1 올리고 올린 값을 돌려준다. 그래서 첫 id 는 1 이다.

    // check_run 은 수동 시퀀스를 지금 제출해도 되는지 Python 과 같은 순서로 검사하고, 지터 여부를 돌려줍니다.
    // 거부 사유는 DecisionError(Python ValueError 문구). battle 이면 자동 사냥 중에도 허용하고 지터를 끈다.
    bool check_run(const RunConditions& conditions, const nlohmann::json& steps, bool battle) const;  // (언어/문법 설명) 끝의 const: 이 멤버 함수는 객체 상태를 바꾸지 않는다는 약속(const 객체에서도 부를 수 있다).

    // manual_running 은 수동 칸의 시퀀스가 아직 끝나지 않았는지입니다(Python manual_future and not done).
    // 다른 입력(사냥·전투·보정 시작)을 막을지 판단하는 기준이다.
    bool manual_running() const { return manual && !manual->result; }  // (언어/문법 설명) manual 은 optional 이라 bool 로 변환되고, manual->result 는 optional 안 객체의 멤버 접근이다.

    // admit 은 priority 의 새 입력을 지금 받을 수 있는지 돌려줍니다.
    // 실행 중인 입력보다 높고 대기 칸보다도 높아야 선점한다. 같거나 낮으면 거절해 줄을 세우지 않는다.
    Admission admit(int priority) const;

    // deliver 는 결과를 수동 칸에 넣습니다(id 가 맞을 때만 true).
    // 결과는 다음 주기의 advance 가 로그로 남기고 칸을 비운다(Python manual_future 처리 순서).
    bool deliver(std::int64_t id, const msg::SequenceResult& result);

    std::optional<ActiveInput> active;    // HID 에 제출해 결과를 기다리는 입력(사냥 포함)
    std::optional<PendingInput> pending;  // active 의 취소를 기다리는 선점 입력
    std::optional<ManualSlot> manual;  // (개발지식을 위한 설명) public 멤버로 둔 것은 DecisionEngine 이 칸을 직접 채우고 비우기 때문이다(작은 내부 부품이라 캡슐화보다 단순함을 택함).

private:
    std::int64_t last_id_ = 0;
};

}  // namespace pi::decide
