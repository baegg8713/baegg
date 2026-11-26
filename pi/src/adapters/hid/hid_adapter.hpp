// HID adapter 입니다: 버스 메시지 ↔ 블루투스 HID(키보드 + 절대좌표 마우스) 입력.
// 판단 계층이 HID 객체·스레드를 모르고 SubmitSequence·SequenceFinished 메시지로만 입력을 주고받게 합니다.
// 원본: legacy/pi_app/native_hid.py(NativeHidController, reserve_input_cpu), legacy/pi_app/services.py(BluetoothService),
// legacy/native/main.cpp. 옛 구조의 별도 프로세스와 stdin/stdout JSON IPC 는 없애고 같은 프로세스 안에서 실행기를 부른다.
#pragma once

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"

namespace pi::adapters {

class HidWorker;
class Transport;

// HidOptions 는 HID adapter 설정입니다.
// 어댑터·장치 이름·CPU 를 조립 지점이 환경 변수(PI_HID_ADAPTER, PI_HID_CPU)에서 정해 넘기게 합니다.
// device_name 은 노트북이 이미 이 이름으로 페어링해 두었으므로 기본값을 바꾸지 않는다.
// cpu 가 비면 PI_HID_CPU 환경 변수, 그것도 없으면 허용된 CPU 중 가장 큰 번호를 쓴다.
// simulate 면 BlueZ 대신 SimulatedTransport 를 쓴다. verify_cursor 면 goto 뒤 첫 누름 전에 CursorCheckRequest 를 낸다.
struct HidOptions {
    std::string adapter = "hci0";
    std::string device_name = "Pi5-ABS-HID";
    std::optional<int> cpu;
    bool simulate = false;
    bool verify_cursor = true;
};

// reserve_input_cpu 는 HID 입력용 CPU 하나를 정해 호출한 스레드(=이후 만들 스레드)가 그 CPU 를 쓰지 않게 합니다.
// 다른 스레드(화면 판독·엔진)가 같은 코어를 차지하면 HID 실행 스레드의 입력 타이밍이 흔들리기 때문이다.
// affinity 는 새 스레드에 상속되므로 app 이 스레드를 만들기 전에 main 스레드에서 불러야 한다.
// 규칙(native_hid.reserve_input_cpu 와 같다): PI_HID_CPU(없으면 허용 CPU 중 최대 번호)를 고르고 환경 변수에 다시 적는다.
// 허용 목록 밖이면 std::invalid_argument. CPU 가 하나뿐이면 제외하지 않는다. affinity API 가 없는 OS 는 -1 을 돌려준다.
int reserve_input_cpu();

// HidAdapter 는 블루투스 HID 서비스의 시작·중지와 시퀀스 실행을 버스에 잇는 adapter 입니다.
// BlueZ 등록·해제는 수 초 걸릴 수 있어 엔진 스레드에서 하지 않고 자기 서비스 스레드에서 하며,
// 입력 실행은 고정 CPU 의 HidWorker 스레드가 한다. 엔진 스레드의 handler 는 넘기기만 하고 바로 돌아간다.
//
// 구독: HidControl(Start/Stop), SubmitSequence, CancelSequence, CursorCheckResult, Shutdown.
// 발행: SequenceFinished(제출마다 정확히 한 번), HidStatus(0.5초마다와 시작·중지 뒤), CursorCheckRequest, LogLine.
class HidAdapter {
public:
    // HidAdapter 는 메시지를 구독하고 서비스 스레드를 띄웁니다. BlueZ 는 HidControl Start 를 받을 때 등록한다.
    // 블루투스를 쓰지 않는 실행에서 어댑터를 건드리지 않게 하려고(Python 판도 연결 버튼에서 시작) 생성만으로는 켜지 않는다.
    HidAdapter(bus::Bus& bus, HidOptions options);
    // ~HidAdapter 는 stop() 과 같습니다.
    // 실행 중 입력을 해제하고 BlueZ 등록을 풀지 않은 채 객체가 사라지면 노트북에 키가 눌린 채 남을 수 있기 때문이다.
    ~HidAdapter();
    HidAdapter(const HidAdapter&) = delete;
    HidAdapter& operator=(const HidAdapter&) = delete;

    // stop 은 실행 중인 시퀀스를 취소·해제하고 BlueZ 등록을 푼 뒤 서비스 스레드를 끝낼 때까지 기다립니다.
    // 종료 순서를 app 이 정할 수 있게 소멸자와 따로 둔다. 두 번 불러도 된다.
    void stop();

private:
    // Command 는 서비스 스레드에 넘기는 명령입니다.
    // 시작·중지는 오래 걸리므로 엔진 스레드에서 큐로만 넘긴다(Python BluetoothService.commands 와 같다).
    enum class Command { Start, Stop, Quit };

    // on_submit·on_cancel·on_cursor_result 는 엔진 스레드의 handler 입니다(설명은 .cpp).
    // 실행기에 넘기기만 하고 바로 돌아가 엔진 루프가 입력 실행을 기다리지 않게 한다.
    void on_submit(const msg::SubmitSequence& message);
    void on_cancel();
    void on_cursor_result(const msg::CursorCheckResult& message);
    // push 는 서비스 스레드 명령 큐에 명령을 넣습니다.
    // Quit 뒤의 명령은 버려, 종료 중에 다시 BlueZ 를 등록하지 않게 한다.
    void push(Command command);
    // service_main·start_service·stop_service·publish_status 는 서비스 스레드에서만 불립니다(설명은 .cpp).
    // BlueZ 등록·해제가 수 초 걸릴 수 있어 엔진 스레드에서 떼어 놓는다.
    void service_main();
    void start_service();
    void stop_service();
    void publish_status();
    // log 는 진단 한 줄을 msg::LogLine(source="hid")으로 냅니다.
    // 옛 pi_hid 의 stderr·Python 로그('BLE 오류' 등)를 앱 로그 한 곳으로 모으기 위한 것이다. 아무 스레드에서 불러도 된다.
    void log(std::string text);

    bus::Bus& bus_;
    const HidOptions options_;
    // worker_mutex_ 는 worker_ 포인터를 지킨다. 엔진 스레드(submit·cancel·cursor 답)가 읽고 서비스 스레드가 바꾼다.
    // transport_ 는 서비스 스레드만 만들고 지우며(실행 스레드는 worker 를 통해서만 쓴다) 같은 락 아래에서 바꾼다.
    std::mutex worker_mutex_;
    std::unique_ptr<Transport> transport_;
    std::unique_ptr<HidWorker> worker_;
    // 마지막 시작 실패 사유다(HidStatus.error). 서비스 스레드에서만 읽고 쓴다.
    std::string last_error_;
    // 서비스 스레드 명령 큐와 그 락·조건 변수다. quit_requested_ 가 서면 더 받지 않는다.
    std::mutex command_mutex_;
    std::condition_variable command_wake_;
    std::deque<Command> commands_;
    bool quit_requested_ = false;
    std::thread service_;
};

}  // namespace pi::adapters
