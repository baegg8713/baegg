// 입력 소유권 규칙입니다: 수동(+전투) 시퀀스 칸과 제출 id 발급, 수동 시퀀스 제출 전 검사.
// 원본: legacy/pi_app/decision.py run_sequence 와 manual_future. HID 실행기는 한 번에 하나만 실행하므로
// Manual·Hunter·Battle 중 하나만 실행 중이게 하고, 제출 id 와 SequenceFinished 를 짝짓는다.
#pragma once

#include <cstdint>
#include <optional>

#include <nlohmann/json.hpp>

#include "decide/input_port.hpp"
#include "messages/hid.hpp"

namespace pi::decide {

// RunConditions 는 수동 시퀀스를 받아도 되는지 판단하는 지금 상태입니다(Python run_sequence 가 읽던 값).
// 부품 상태를 직접 읽지 않고 값으로 받아, 검사 순서를 엔진 없이 테스트할 수 있게 한다.
struct RunConditions {
    bool closing = false;
    bool rejection_paused = false;
    bool corner_active = false;
    bool hunter_enabled = false;
    bool hunter_running = false;
    HidReadiness ble;
    bool world_battle = false;   // 전투 중이면 지터를 끈다(지연이 고정이어야 판독과 맞는다)
};

// ManualSlot 은 수동(또는 전투) 시퀀스 한 건입니다(Python manual_future).
// result 가 있으면 끝났고 아직 거두지 않은 것이다.
struct ManualSlot {
    std::int64_t id = 0;
    msg::InputOwner owner = msg::InputOwner::Manual;
    std::optional<msg::SequenceResult> result;
};

// InputArbiter 는 수동 시퀀스 칸과 id 발급기를 들고 있습니다.
// 전투 입력도 Python 처럼 이 칸을 함께 차지해, 수동 입력·자동 사냥과 겹치지 않게 한다.
class InputArbiter {
public:
    // next_id 는 새 제출 id 입니다(1 부터, 겹치지 않는다).
    // 수동·사냥·전투 제출이 같은 번호 공간을 써야 SequenceFinished 를 주인에게 정확히 짝지을 수 있다.
    std::int64_t next_id() { return ++last_id_; }

    // check_run 은 수동 시퀀스를 지금 제출해도 되는지 Python 과 같은 순서로 검사하고, 지터 여부를 돌려줍니다.
    // 거부 사유는 DecisionError(Python ValueError 문구). battle 이면 자동 사냥 중에도 허용하고 지터를 끈다.
    bool check_run(const RunConditions& conditions, const nlohmann::json& steps, bool battle) const;

    // manual_running 은 수동 칸의 시퀀스가 아직 끝나지 않았는지입니다(Python manual_future and not done).
    // 다른 입력(사냥·전투·보정 시작)을 막을지 판단하는 기준이다.
    bool manual_running() const { return manual && !manual->result; }

    // deliver 는 결과를 수동 칸에 넣습니다(id 가 맞을 때만 true).
    // 결과는 다음 주기의 advance 가 로그로 남기고 칸을 비운다(Python manual_future 처리 순서).
    bool deliver(std::int64_t id, const msg::SequenceResult& result);

    std::optional<ManualSlot> manual;

private:
    std::int64_t last_id_ = 0;
};

}  // namespace pi::decide
