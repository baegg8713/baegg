/*
 * [파일 개요] hid_adapter.hpp
 * (앱으로서 설명) HID adapter 는 앱의 "손" 이다. 판단 계층(DecisionEngine·Hunter·BattleCamera)이 "우클릭해라", "Esc 눌러라" 같은
 *   시퀀스를 SubmitSequence 메시지로 버스에 올리면, 이 adapter 가 받아 블루투스 키보드/마우스 입력으로 실제 노트북에 보낸다.
 *   끝나면 SequenceFinished(completed/cancelled/cursor_unconfirmed/failed/busy)로 결과를 돌려준다.
 *   UI 의 연결 탭 "블루투스 연결 / 광고" 버튼은 HidControl(Start/Stop)로 오고, 0.5초마다 HidStatus 로 상태(구독 여부 등)를 알린다.
 * (개발지식을 위한 설명) 이 프로젝트의 계층 구조에서 adapters/ 는 "외부 경계" 다. 외부 시스템(BlueZ·하드웨어)과 버스 메시지 사이의
 *   번역만 하고 게임 판단은 하지 않는다. 다른 계층의 헤더는 include 할 수 없고(tools/check_layers.cmake 가 검사),
 *   bus·messages·common 만 쓴다. 그래서 판단 계층은 블루투스가 무엇인지 전혀 모른 채 메시지만 보낸다.
 * (개발지식을 위한 설명) 스레드 3종이 관여한다: 엔진 스레드(버스 handler, 오래 막으면 안 됨) / 서비스 스레드(BlueZ 등록·해제, 수 초 걸림)
 *   / HID 실행 스레드(HidWorker, 고정 CPU 에서 정확한 타이밍으로 누름·뗌). 이 파일은 이들 사이의 넘겨주기 규칙을 정한다.
 */
// HID adapter 입니다: 버스 메시지 ↔ 블루투스 HID(키보드 + 절대좌표 마우스) 입력.
// 판단 계층이 HID 객체·스레드를 모르고 SubmitSequence·SequenceFinished 메시지로만 입력을 주고받게 합니다.
// 원본: legacy/pi_app/native_hid.py(NativeHidController, reserve_input_cpu), legacy/pi_app/services.py(BluetoothService),
// legacy/native/main.cpp. 옛 구조의 별도 프로세스와 stdin/stdout JSON IPC 는 없애고 같은 프로세스 안에서 실행기를 부른다.
#pragma once  // (언어/문법 설명) 헤더 중복 포함 방지.

#include <condition_variable>  // (언어/문법 설명) condition_variable: 조건이 될 때까지 스레드를 재우고 다른 스레드가 notify 로 깨우는 동기화 도구.
#include <deque>  // (언어/문법 설명) deque: 앞뒤 양쪽에서 넣고 빼기 빠른 큐. 여기서는 FIFO 명령 큐로 쓴다.
#include <memory>
#include <mutex>  // (언어/문법 설명) mutex: 한 번에 한 스레드만 임계 구역에 들어가게 하는 잠금.
#include <optional>  // (언어/문법 설명) optional<T>: 값이 '있거나 없거나' 를 표현(C++17). 포인터 없이 '설정 안 됨' 을 나타낸다.
#include <string>
#include <thread>  // (언어/문법 설명) std::thread: OS 스레드 하나를 소유하는 객체. 소멸 전에 join 또는 detach 해야 한다.

#include "bus/bus.hpp"  // (앱으로서 설명) 계층 사이 유일한 통로인 메시지 버스.
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"

namespace pi::adapters {

// (언어/문법 설명) 전방 선언(forward declaration): 포인터·참조·unique_ptr 멤버로만 쓰면 완전한 정의가 필요 없어
// (언어/문법 설명) 헤더를 include 하지 않아도 된다. 컴파일 의존을 줄여 빌드가 빨라지고 GIO 같은 의존이 퍼지지 않는다.
// (언어/문법 설명) 단, unique_ptr<불완전타입> 멤버는 소멸자를 .cpp 에 정의해야 한다(그래서 ~HidAdapter 가 .cpp 에 있다).
class HidWorker;
class Transport;

// HidOptions 는 HID adapter 설정입니다.
// 어댑터·장치 이름·CPU 를 조립 지점이 환경 변수(PI_HID_ADAPTER, PI_HID_CPU)에서 정해 넘기게 합니다.
// device_name 은 노트북이 이미 이 이름으로 페어링해 두었으므로 기본값을 바꾸지 않는다.
// cpu 가 비면 PI_HID_CPU 환경 변수, 그것도 없으면 허용된 CPU 중 가장 큰 번호를 쓴다.
// simulate 면 BlueZ 대신 SimulatedTransport 를 쓴다. verify_cursor 면 goto 뒤 첫 누름 전에 CursorCheckRequest 를 낸다.
/*
 * (앱으로서 설명) app/ 조립 지점(App)이 환경 변수(PI_HID_ADAPTER, PI_HID_CPU, PI_HID_SIMULATE)를 읽어 채워 넘기는 설정 묶음.
 *   device_name "Pi5-ABS-HID" 는 노트북(Windows)이 이미 이 이름으로 페어링해 두었으므로 바꾸면 재페어링이 필요하다.
 * (개발지식을 위한 설명) 설정을 환경 변수에서 직접 읽지 않고 struct 로 주입받으면, 테스트가 원하는 값(simulate=true 등)을
 *   코드로 넣을 수 있다. 전역 상태에 의존하지 않는 것이 테스트 가능성의 핵심이다.
 * (언어/문법 설명) 집합체(aggregate) struct + 기본 멤버 초기값. HidOptions o; o.simulate = true; 처럼 쓰거나
 *   HidOptions{.simulate = true} 같은 C++20 지정 초기화(designated initializer)도 가능하다.
 */
struct HidOptions {
    std::string adapter = "hci0";
    std::string device_name = "Pi5-ABS-HID";
    std::optional<int> cpu;  // (언어/문법 설명) 비어 있으면(std::nullopt) '지정 안 함' 이라는 뜻. int 의 특수값(-1) 대신 의미를 타입으로 드러낸다.
    bool simulate = false;
    bool verify_cursor = true;
};

// reserve_input_cpu 는 HID 입력용 CPU 하나를 정해 호출한 스레드(=이후 만들 스레드)가 그 CPU 를 쓰지 않게 합니다.
// 다른 스레드(화면 판독·엔진)가 같은 코어를 차지하면 HID 실행 스레드의 입력 타이밍이 흔들리기 때문이다.
// affinity 는 새 스레드에 상속되므로 app 이 스레드를 만들기 전에 main 스레드에서 불러야 한다.
// 규칙(native_hid.reserve_input_cpu 와 같다): PI_HID_CPU(없으면 허용 CPU 중 최대 번호)를 고르고 환경 변수에 다시 적는다.
// 허용 목록 밖이면 std::invalid_argument. CPU 가 하나뿐이면 제외하지 않는다. affinity API 가 없는 OS 는 -1 을 돌려준다.
/*
 * (앱으로서 설명) main() 이 맨 처음(어떤 스레드도 만들기 전에) 부르는 함수. Pi 5 의 4코어 중 하나(기본: 가장 큰 번호)를
 *   HID 입력 전용으로 비워 둔다. 화면 판독(OpenCV)이 CPU 를 꽉 써도 키를 누르고 떼는 100ms/120ms 타이밍이 흔들리지 않게 하려는 것.
 * (개발지식을 위한 설명) CPU affinity(친화도): 스레드가 실행될 수 있는 CPU 집합. Linux 에서 새 스레드는 만든 스레드의
 *   affinity 를 물려받는다. 그래서 main 스레드에서 HID CPU 를 빼 두면 이후 생기는 모든 스레드가 그 CPU 를 쓰지 않고,
 *   HidWorker 만 나중에 그 CPU 로 스스로 고정(pinning)한다. 실시간 OS 가 아니어도 지연 흔들림(jitter)을 줄이는 흔한 기법이다.
 *   OpenBLAS 처럼 main 전에 스레드를 만드는 라이브러리는 물려받지 않으므로 start_pi.sh 가 OPENBLAS_NUM_THREADS=1 로 막는다.
 * (언어/문법 설명) 자유 함수(클래스 밖 함수) 선언. 정의는 hid_adapter.cpp. 오류는 반환값이 아니라 예외(std::invalid_argument)로 알린다.
 */
int reserve_input_cpu();

// HidAdapter 는 블루투스 HID 서비스의 시작·중지와 시퀀스 실행을 버스에 잇는 adapter 입니다.
// BlueZ 등록·해제는 수 초 걸릴 수 있어 엔진 스레드에서 하지 않고 자기 서비스 스레드에서 하며,
// 입력 실행은 고정 CPU 의 HidWorker 스레드가 한다. 엔진 스레드의 handler 는 넘기기만 하고 바로 돌아간다.
//
// 구독: HidControl(Start/Stop), SubmitSequence, CancelSequence, CursorCheckResult, Shutdown.
// 발행: SequenceFinished(제출마다 정확히 한 번), HidStatus(0.5초마다와 시작·중지 뒤), CursorCheckRequest, LogLine.
/*
 * (앱으로서 설명) HidAdapter 는 버스 ↔ 블루투스 HID 를 잇는 "버스에 붙는 유일한 HID 클래스" 다.
 *   - SubmitSequence 를 받으면: 검증(common::validate_sequence) → 서비스가 꺼져 있으면 failed → 실행 중이면 busy → HidWorker 에 넘김.
 *   - CancelSequence·Shutdown 을 받으면: 실행 중 시퀀스에 취소 표시(실행기가 키를 모두 떼고 cancelled 결과를 낸다).
 *   - CursorCheckResult 를 받으면: 실행기가 기다리는 커서 확인에 답을 전달(goto 뒤 클릭 전에 화면으로 커서 위치 확인).
 *   - HidControl Start/Stop 은 서비스 스레드 명령 큐로 넘겨 BlueZ 등록/해제를 거기서 한다.
 * (개발지식을 위한 설명) "생산자-소비자 + 전용 작업 스레드" 패턴: 엔진 스레드의 handler 는 즉시 돌아와야 하므로
 *   느린 일(BlueZ D-Bus 호출 수 초)은 명령 큐(commands_)에 넣고, 서비스 스레드가 condition_variable 로 기다렸다 꺼내 처리한다.
 *   제출마다 결과를 "정확히 한 번" 내는 것이 계약이다. 판단 계층은 그 결과를 받아야 다음 입력을 낼 수 있기 때문이다.
 * (언어/문법 설명) RAII: 생성자에서 스레드를 띄우고 소멸자에서 stop()(=join)으로 거둔다. 객체 수명 = 자원 수명.
 *   복사 생성자·복사 대입을 = delete 로 막아 스레드·뮤텍스를 가진 객체가 실수로 복사되지 않게 한다.
 */
class HidAdapter {
public:
    // HidAdapter 는 메시지를 구독하고 서비스 스레드를 띄웁니다. BlueZ 는 HidControl Start 를 받을 때 등록한다.
    // 블루투스를 쓰지 않는 실행에서 어댑터를 건드리지 않게 하려고(Python 판도 연결 버튼에서 시작) 생성만으로는 켜지 않는다.
    // (언어/문법 설명) bus::Bus& 참조 멤버로 보관: 버스는 App 이 소유하고 adapter 는 빌려 쓴다(버스가 adapter 보다 오래 산다는 전제).
    HidAdapter(bus::Bus& bus, HidOptions options);
    // ~HidAdapter 는 stop() 과 같습니다.
    // 실행 중 입력을 해제하고 BlueZ 등록을 풀지 않은 채 객체가 사라지면 노트북에 키가 눌린 채 남을 수 있기 때문이다.
    ~HidAdapter();
    HidAdapter(const HidAdapter&) = delete;  // (언어/문법 설명) = delete: 복사 생성자를 지워 복사를 컴파일 오류로 만든다.
    HidAdapter& operator=(const HidAdapter&) = delete;  // (언어/문법 설명) 복사 대입 연산자도 삭제. 이동도 선언하지 않았으므로 자동 생성되지 않는다.

    // stop 은 실행 중인 시퀀스를 취소·해제하고 BlueZ 등록을 푼 뒤 서비스 스레드를 끝낼 때까지 기다립니다.
    // 종료 순서를 app 이 정할 수 있게 소멸자와 따로 둔다. 두 번 불러도 된다.
    void stop();

private:
    // Command 는 서비스 스레드에 넘기는 명령입니다.
    // 시작·중지는 오래 걸리므로 엔진 스레드에서 큐로만 넘긴다(Python BluetoothService.commands 와 같다).
    // (언어/문법 설명) enum class: 범위 있는 열거형. Command::Start 처럼 이름을 붙여 써야 하고 int 로 암묵 변환되지 않아 안전하다.
    enum class Command { Start, Stop, Quit };

    // on_submit·on_cancel·on_cursor_result 는 엔진 스레드의 handler 입니다(설명은 .cpp).
    // 실행기에 넘기기만 하고 바로 돌아가 엔진 루프가 입력 실행을 기다리지 않게 한다.
    void on_submit(const msg::SubmitSequence& message);
    void on_cancel(std::optional<std::int64_t> id = std::nullopt);
    void on_cursor_result(const msg::CursorCheckResult& message);
    // push 는 서비스 스레드 명령 큐에 명령을 넣습니다.
    // Quit 뒤의 명령은 버려, 종료 중에 다시 BlueZ 를 등록하지 않게 한다.
    void push(Command command);
    // service_main·start_service·stop_service·publish_status 는 서비스 스레드에서만 불립니다(설명은 .cpp).
    // BlueZ 등록·해제가 수 초 걸릴 수 있어 엔진 스레드에서 떼어 놓는다.
    void service_main();
    void start_service();
    void stop_service();
    bool publish_status();
    // log 는 진단 한 줄을 msg::LogLine(source="hid")으로 냅니다.
    // 옛 pi_hid 의 stderr·Python 로그('BLE 오류' 등)를 앱 로그 한 곳으로 모으기 위한 것이다. 아무 스레드에서 불러도 된다.
    void log(std::string text);

    // (개발지식을 위한 설명) 아래 멤버들은 "어느 스레드가 무엇을 만지는가" 로 나뉜다. 여러 스레드가 함께 만지는 값만 락으로 지킨다.
    // (개발지식을 위한 설명) worker_mutex_ ↔ worker_/transport_ (엔진 스레드가 읽고 서비스 스레드가 바꿈),
    // (개발지식을 위한 설명) command_mutex_ ↔ commands_/quit_requested_ (엔진 스레드가 넣고 서비스 스레드가 꺼냄).
    bus::Bus& bus_;
    const HidOptions options_;  // (언어/문법 설명) const 멤버: 생성 뒤 바뀌지 않음을 타입으로 보장(스레드 간 공유해도 읽기만 하므로 안전).
    // worker_mutex_ 는 worker_ 포인터를 지킨다. 엔진 스레드(submit·cancel·cursor 답)가 읽고 서비스 스레드가 바꾼다.
    // transport_ 는 서비스 스레드만 만들고 지우며(실행 스레드는 worker 를 통해서만 쓴다) 같은 락 아래에서 바꾼다.
    std::mutex worker_mutex_;
    std::unique_ptr<Transport> transport_;  // (언어/문법 설명) unique_ptr 로 단독 소유. reset/이동으로 소멸 시점을 직접 정할 수 있다(stop_service 참고).
    std::unique_ptr<HidWorker> worker_;
    // 마지막 시작 실패 사유다(HidStatus.error). 서비스 스레드에서만 읽고 쓴다.
    std::string last_error_;
    // 서비스 스레드 명령 큐와 그 락·조건 변수다. quit_requested_ 가 서면 더 받지 않는다.
    std::mutex command_mutex_;
    std::condition_variable command_wake_;
    std::deque<Command> commands_;
    bool quit_requested_ = false;
    std::thread service_;  // (앱으로서 설명) 서비스 스레드. 생성자에서 시작되고 stop() 에서 join 된다.
};

}  // namespace pi::adapters
