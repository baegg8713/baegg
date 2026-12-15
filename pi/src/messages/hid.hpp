/*
 * [파일 개요] src/messages/hid.hpp — 블루투스 HID(키보드·마우스 입력) 경로의 메시지
 *
 * (앱으로서 설명)
 *   이 앱의 "손" 에 해당한다. Pi 는 BLE HID 장치(Pi5-ABS-HID)로 노트북에 키·마우스 입력을 보낸다.
 *   흐름: 판단 계층(Hunter 의 자동 우클릭, BattleCamera 의 전투 입력, UI 의 수동 시퀀스 실행)이 SubmitSequence 를 publish
 *         → HidAdapter 가 받아 HidWorker(고정 CPU 스레드)에서 시퀀스를 실행 → 끝나면 SequenceFinished publish
 *         → DecisionEngine 이 id 로 주인(수동/사냥/전투)을 찾아 결과를 전달.
 *   UI 의 "블루투스 연결" 버튼은 HidControl, HID 서비스 상태(구독 여부 등)는 HidStatus 로 0.5초마다 온다.
 *
 * (개발지식을 위한 설명)
 *   - 비동기 요청/응답을 "요청 id" 로 짝짓는 패턴(correlation id). 판단 계층은 Future/콜백을 들고 있지 않아도 된다.
 *   - "한 번에 하나만 실행, 줄 세우지 않음(busy 즉시 반환)" 은 입력이 쌓였다가 엉뚱한 시점에 실행되는 사고를 막는 설계다.
 *   - 제출마다 결과가 "정확히 한 번" 온다는 계약 덕분에 판단 계층의 상태 기계가 단순해진다.
 *
 * (언어/문법 설명)
 *   enum class, 중첩 enum(HidControl::Action), switch 로 enum → 문자열 변환, std::optional 이 쓰인다.
 */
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

/*
 * (앱으로서 설명) Manual=시퀀스 탭·미리보기 등 사용자 실행, Hunter=필드 자동 사냥, Battle=전투 자동 입력,
 *   Trigger=거절 14 처리(사진 전 커서 이동·공지 입력). 결과를 받은 DecisionEngine 이 이 값으로 누구에게 줄지 정한다.
 */
// InputOwner 는 시퀀스를 낸 판단 주체입니다.
// 실행기는 한 번에 하나만 실행하므로, 판단 계층이 누구의 입력이 실행 중인지 결과로 구분하게 합니다.
enum class InputOwner { Manual, Hunter, Battle, Trigger };

/*
 * (앱으로서 설명)
 *   steps 예: [{"goto":{"x":960,"y":540}}, {"click":1}, {"wait":200}, {"key":"F"}] 같은 JSON 배열.
 *   제출 전에 판단 계층이 common::validate_sequence 로 검증하고, HidAdapter 도 실행 전에 다시 검증한다(이중 검증).
 *   jitter=true 면 대기 시간을 +1~10% 무작위로 늘려 기계적인 입력 간격이 드러나지 않게 한다.
 * (언어/문법 설명) Json steps: nlohmann::json 값. 배열·객체·숫자 등 어떤 JSON 이든 담는다.
 */
// SubmitSequence 는 시퀀스 실행 요청입니다.
// steps 는 사용자 JSON 시퀀스 형식([{"goto":{"x":..,"y":..}}, {"wait":ms}, ...])이고, 판단 계층이 common/sequence 로 미리 검증한 것이다.
// 실행 중인 시퀀스가 있으면 HID adapter 는 status=busy 결과를 바로 돌려준다(줄 세우지 않는다).
struct SubmitSequence {
    std::int64_t id = 0;
    InputOwner owner = InputOwner::Manual;
    Json steps;
    bool jitter = true;
    bool confirm_final_goto = false;
};

// CancelSequence 는 실행 중인 시퀀스를 취소합니다. 결과는 cancelled 로 따로 온다.
// id 가 있으면 그 제출이 실행 중일 때만 취소한다. 다른 주인의 입력을 잘못 끊지 않게 하려는 것이다.
// id 가 없으면(종료 등) 실행 중인 것을 무엇이든 취소한다. 실행 중인 것이 없으면 아무 일도 없다.
struct CancelSequence {
    std::optional<std::int64_t> id;
};

/*
 * (앱으로서 설명) BLE 로 보고서(report) 하나를 보낸 기록. 결과 로그·전투 진단에서 "언제 어떤 키를 눌렀고 BlueZ 가 받았는지" 를 본다.
 * (개발지식을 위한 설명) accepted 는 Pi 의 로컬 D-Bus 가 받았다는 뜻일 뿐, 노트북이 처리했다는 보장은 아니다(ARCHITECTURE §10).
 */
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

// (앱으로서 설명) Completed=정상 완료, Failed=전송 실패 등, Cancelled=CancelSequence 로 취소, Busy=이미 다른 시퀀스 실행 중,
// (앱으로서 설명) CursorUnconfirmed=goto 뒤 커서가 목표에 도착했는지 확인하지 못해 클릭 전에 멈춤(사냥은 이 대상만 건너뛴다).
// SequenceStatus 는 실행 결과 종류입니다.
enum class SequenceStatus { Completed, Failed, Cancelled, Busy, CursorUnconfirmed };

// (언어/문법 설명) inline 함수: 헤더에 정의해도 중복 정의 오류가 없다. const char* 는 C 문자열 리터럴(정적 수명)을 가리키는 포인터라 반환해도 안전하다.
// (개발지식을 위한 설명) switch 에 default 를 두지 않으면 enum 값이 새로 생겼을 때 컴파일러(-Wall)가 "처리 안 한 값" 경고를 내 준다.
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

/*
 * (앱으로서 설명) HidWorker 가 시퀀스를 끝낸 뒤 채우는 실행 보고서. 진행 단계 수, 걸린 시간, 실패 단계, 보고서 목록,
 *   측정한 대기 시간(waits), 실행 CPU(io_cpu) 등이 담겨 로그·진단으로 남는다.
 * (언어/문법 설명)
 *   Json waits = Json::array(); 는 기본값을 "빈 JSON 배열" 로 준다(아무것도 안 주면 null).
 *   bool ok() const { ... } 처럼 struct 안에 정의한 멤버 함수는 암시적으로 inline 이다.
 */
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

// (앱으로서 설명) HidAdapter → DecisionEngine. id 는 SubmitSequence.id 와 같아 어느 제출의 결과인지 짝지을 수 있다.
// SequenceFinished 는 SubmitSequence 의 결과입니다(busy 포함, 제출마다 정확히 한 번).
struct SequenceFinished {
    std::int64_t id = 0;
    InputOwner owner = InputOwner::Manual;
    SequenceResult result;
};

// (언어/문법 설명) struct 안에 enum class 를 선언하고 곧바로 그 타입의 멤버(action)를 기본값과 함께 선언하는 축약 문법이다.
// HidControl 은 블루투스 HID 서비스를 켜고 끄는 명령입니다(연결 탭 버튼).
struct HidControl {
    enum class Action { Start, Stop } action = Action::Start;
};

// (앱으로서 설명) keyboard/absolute_mouse 는 노트북(Windows)이 해당 특성의 notify 를 구독했는지 = 실제로 입력을 받을 준비가 됐는지.
// (앱으로서 설명) 시퀀스가 마우스를 쓰는데 absolute_mouse 가 false 면 InputArbiter 가 실행을 거부한다(BLE 미연결).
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
