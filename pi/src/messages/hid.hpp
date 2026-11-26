// HID(블루투스 키보드·마우스) 경로의 메시지입니다: 판단 → HID adapter → 판단.
// 판단 계층이 HID 객체·Future 를 들고 있지 않고, 제출 id 로 결과를 짝지어 받게 합니다.
// 원본: legacy/pi_app/native_hid.py, legacy/hid_sequence.py(SequenceResult), legacy/native/hid_worker.cpp.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "messages/common.hpp"

namespace pi::msg {

// InputOwner 는 시퀀스를 낸 판단 주체입니다.
// 실행기는 한 번에 하나만 실행하므로, 판단 계층이 누구의 입력이 실행 중인지 결과로 구분하게 합니다.
enum class InputOwner { Manual, Hunter, Battle, Trigger };

// SubmitSequence 는 시퀀스 실행 요청입니다.
// steps 는 사용자 JSON 시퀀스 형식([{"goto":{"x":..,"y":..}}, {"wait":ms}, ...])이고, 판단 계층이 common/sequence 로 미리 검증한 것이다.
// 실행 중인 시퀀스가 있으면 HID adapter 는 status=busy 결과를 바로 돌려준다(줄 세우지 않는다).
struct SubmitSequence {
    std::int64_t id = 0;
    InputOwner owner = InputOwner::Manual;
    Json steps;
    bool jitter = true;
};

// CancelSequence 는 실행 중인 시퀀스를 취소합니다. 결과는 cancelled 로 따로 온다.
// 실행 중인 것이 없으면 아무 일도 없다.
struct CancelSequence {};

// HidReport 는 보고서 한 번의 전송 기록입니다(C++ hid_worker reports 항목).
// step 은 그 보고서를 보낸 단계 번호(0부터)이고, 시퀀스가 끝난 뒤(완료·취소·실패 뒤)의 마지막 해제 보고서는 단계 밖이라 비어 있다.
// 옛 JSON 결과의 "step": null 과 같게 기록하려고 optional 이다(-1 같은 약속 값을 받는 쪽마다 해석하지 않게).
struct HidReport {
    std::optional<int> step;
    std::string channel;   // "keyboard" | "absolute mouse"
    bool pressed = false;
    double start_ms = 0;
    double end_ms = 0;
    bool accepted = false;
    int cpu = -1;
};

// SequenceStatus 는 실행 결과 종류입니다.
enum class SequenceStatus { Completed, Failed, Cancelled, Busy, CursorUnconfirmed };

// status_text 는 Python 과 같은 결과 문자열입니다(로그·진단 기록용).
inline const char* status_text(SequenceStatus status) {
    switch (status) {
        case SequenceStatus::Completed: return "completed";
        case SequenceStatus::Failed: return "failed";
        case SequenceStatus::Cancelled: return "cancelled";
        case SequenceStatus::Busy: return "busy";
        case SequenceStatus::CursorUnconfirmed: return "cursor_unconfirmed";
    }
    return "";
}

// SequenceResult 는 시퀀스 실행 결과입니다(Python hid_sequence.SequenceResult).
// completed 는 BlueZ 가 보고서를 받아들였다는 뜻이고 Windows·게임이 처리했다는 확인이 아니다.
struct SequenceResult {
    SequenceStatus status = SequenceStatus::Failed;
    int steps_total = 0;
    int steps_completed = 0;
    double elapsed_ms = 0;
    std::uint64_t seed = 0;
    std::string error;
    std::optional<int> failed_step;
    std::vector<HidReport> reports;
    Json waits = Json::array();
    Json step_timings = Json::array();
    std::vector<std::string> release_errors;
    std::optional<int> io_cpu;
    std::optional<double> queue_ms;
    std::optional<double> completed_mono;   // 실행기가 끝낸 steady 시각
    bool ok() const { return status == SequenceStatus::Completed; }
};

// SequenceFinished 는 SubmitSequence 의 결과입니다(busy 포함, 제출마다 정확히 한 번).
struct SequenceFinished {
    std::int64_t id = 0;
    InputOwner owner = InputOwner::Manual;
    SequenceResult result;
};

// HidControl 은 블루투스 HID 서비스를 켜고 끄는 명령입니다(연결 탭 버튼).
struct HidControl {
    enum class Action { Start, Stop } action = Action::Start;
};

// HidStatus 는 HID 서비스 상태입니다(Python ble_status dict). 0.5초마다와 바뀔 때 온다.
// 판단 계층은 running·keyboard·absolute_mouse 로 입력 가능 여부를 정한다.
struct HidStatus {
    bool running = false;
    bool keyboard = false;          // 키보드 notify 구독
    bool absolute_mouse = false;    // 절대 마우스 notify 구독
    std::optional<int> io_cpu;
    std::string adapter;
    std::string error;              // 시작 실패 사유
    Json detail = Json::object();   // 그 밖의 값(protocol_mode 등)
};

}  // namespace pi::msg
