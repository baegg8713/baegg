/*
 * [파일 개요] hid_adapter.cpp
 * (앱으로서 설명) 판단 계층이 보낸 SubmitSequence 가 실제 입력 실행으로 이어지는 "접수 창구" 의 구현이다.
 *   흐름: 엔진 스레드 on_submit(검증·넘기기) → HidWorker 실행 스레드(누름·뗌) → SequenceFinished publish → 판단 계층.
 *   그리고 UI 의 연결 버튼 → HidControl → 서비스 스레드 start_service(BlueZ 등록) → 0.5초마다 HidStatus.
 * (개발지식을 위한 설명) 이 파일에서 볼 동시성 기법: 명령 큐 + condition_variable::wait_for(타임아웃 겸 주기 폴링),
 *   "락 안에서 포인터만 빼고 락 밖에서 소멸" (긴 정리 작업이 다른 스레드를 막지 않게), CPU affinity 조작(sched_*affinity).
 * (언어/문법 설명) 익명 네임스페이스, constexpr, 람다 캡처 [this], std::lock_guard/unique_lock, std::make_unique, 예외 처리가 등장한다.
 */
// HidAdapter 구현입니다(hid_adapter.hpp).
// 엔진 스레드의 handler 는 검증·넘기기만 하고, BlueZ 시작·중지와 상태 폴링은 서비스 스레드가, 입력 실행은 HidWorker 스레드가 한다.
#include "adapters/hid/hid_adapter.hpp"

#include <chrono>
#include <cstdlib>  // (언어/문법 설명) std::getenv(환경 변수 읽기), std::stoi 는 <string>.
#include <set>  // (언어/문법 설명) std::set: 정렬된 중복 없는 집합(트리). rbegin() 이 가장 큰 값이다.
#include <stdexcept>
#include <utility>
// (언어/문법 설명) #ifdef __linux__: 전처리기 조건부 컴파일. Linux 에서만 이 줄들이 컴파일된다(다른 OS 빌드도 깨지지 않게).
#ifdef __linux__
#include <sched.h>  // (개발지식을 위한 설명) sched.h: Linux 스케줄러 API(sched_getaffinity/sched_setaffinity, cpu_set_t, CPU_* 매크로).
#endif

#include "adapters/hid/hid_worker.hpp"
#include "adapters/hid/transport.hpp"
#include "common/sequence.hpp"
#include "messages/storage.hpp"

namespace pi::adapters {
namespace {  // (언어/문법 설명) 익명 네임스페이스: 안의 이름은 이 .cpp 파일에서만 보인다(C 의 static 함수와 같은 내부 링크).

// kStatusPeriod 는 HidStatus 를 다시 보내는 주기(0.5초)입니다.
// 명령이 없어도 주기적으로 보내야 판단 계층·연결 탭이 키보드·마우스 구독 변화를 알 수 있다(Python BluetoothService 와 같다).
constexpr auto kStatusPeriod = std::chrono::milliseconds(500);  // (언어/문법 설명) constexpr: 컴파일 시간 상수. auto 로 chrono::milliseconds 타입이 추론된다.

// kLogSource 는 이 adapter 가 내는 LogLine 의 source 값입니다.
// 로그 화면·기록에서 HID 진단을 다른 부품과 구분하려고 둔다.
constexpr const char* kLogSource = "hid";  // (언어/문법 설명) constexpr const char*: 문자열 리터럴을 가리키는 컴파일 시간 상수 포인터.

// finished 는 실행기에 넘기지 못한 제출의 결과(busy·검증 실패·서비스 없음)를 만듭니다.
// 제출마다 결과가 정확히 한 번 나가야 판단 계층이 기다림을 풀 수 있기 때문이다.
// (앱으로서 설명) busy·검증 실패·서비스 꺼짐처럼 실행기까지 가지 못한 제출에도 결과를 꼭 한 번 내야
// (앱으로서 설명) 판단 계층의 InputArbiter/Hunter 가 '기다리는 중' 상태에서 빠져나온다. 그 결과 메시지를 만드는 도우미다.
msg::SequenceFinished finished(const msg::SubmitSequence& message, msg::SequenceStatus status, int steps_total,
                               std::string error) {
    msg::SequenceFinished out;
    out.id = message.id;
    out.owner = message.owner;
    out.result.status = status;
    out.result.steps_total = steps_total;
    out.result.error = std::move(error);
    return out;
}

// resolve_cpu 는 실행 스레드를 고정할 CPU 를 정합니다: 옵션 → PI_HID_CPU → -1(허용 CPU 중 최대).
// reserve_input_cpu 가 앱 affinity 에서 그 CPU 를 뺀 뒤라 -1 로 고르면 다른 CPU 가 골라지므로 환경 변수를 먼저 본다.
int resolve_cpu(const HidOptions& options) {
    if (options.cpu) return *options.cpu;
    if (const char* text = std::getenv("PI_HID_CPU")) return std::stoi(text);  // (언어/문법 설명) 조건 안의 선언(declaration in condition): text 가 nullptr 이 아니면 참이고, text 는 if 안에서만 보인다(C++17 의 if (초기화; 조건) 문법과는 다른 오래된 문법).
    return -1;
}

}  // namespace

/*
 * (앱으로서 설명) 앱 기동 첫 단계(main.cpp)에서 한 번 불린다. Pi 5 기본값이면 CPU 3 을 HID 전용으로 정한다.
 * (개발지식을 위한 설명) 순서: ① 지금 프로세스가 쓸 수 있는 CPU 집합(mask) 읽기 → ② 후보 고르기(PI_HID_CPU 또는 최대 번호)
 *   → ③ 후보가 집합 밖이면 설정 오류로 기동 중단 → ④ 고른 값을 환경 변수에 다시 써서 HidWorker 가 같은 번호를 쓰게 함
 *   → ⑤ CPU 가 2개 이상일 때만 main 스레드 mask 에서 그 CPU 를 뺀다(1개면 빼면 실행할 CPU 가 없어진다).
 *   sched_*affinity 의 첫 인자 0 은 "호출한 스레드 자신" 이다. 이후 만든 스레드는 이 줄어든 mask 를 물려받는다.
 * (언어/문법 설명) cpu_set_t 는 비트 집합 구조체이고, CPU_ZERO/CPU_SET/CPU_ISSET/CPU_CLR 매크로로 다룬다(C API).
 */
int reserve_input_cpu() {
#ifdef __linux__
    cpu_set_t mask;  // (개발지식을 위한 설명) cpu_set_t: CPU 번호마다 비트 하나인 집합.
    CPU_ZERO(&mask);
    if (sched_getaffinity(0, sizeof mask, &mask) != 0) throw std::runtime_error("read app CPU affinity failed");  // (언어/문법 설명) sizeof mask: 변수에 쓰는 sizeof 는 괄호 없이도 된다. 0 이 아닌 반환은 실패.
    std::set<int> available;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)  // (언어/문법 설명) 중괄호 없는 for: 다음 한 문장(if)만 반복 본문이다.
        if (CPU_ISSET(cpu, &mask)) available.insert(cpu);
    if (available.empty()) throw std::runtime_error("app CPU affinity is empty");
    int chosen = *available.rbegin();  // (언어/문법 설명) *available.rbegin(): 역방향 반복자의 첫 원소 = 집합의 최댓값.
    if (const char* text = std::getenv("PI_HID_CPU")) chosen = std::stoi(text);
    if (!available.count(chosen)) {  // (언어/문법 설명) set::count 는 있으면 1, 없으면 0. ! 로 '없으면' 을 표현한다(C++20 에서는 contains 도 있다).
        // Python 의 sorted(set) 표기([0, 1, 2])와 같게 쓴다.
        std::string list = "[";
        for (auto it = available.begin(); it != available.end(); ++it) {
            if (it != available.begin()) list += ", ";
            list += std::to_string(*it);
        }
        list += "]";
        throw std::invalid_argument("PI_HID_CPU=" + std::to_string(chosen) + " is outside the app CPU mask " + list);
    }
    setenv("PI_HID_CPU", std::to_string(chosen).c_str(), 1);  // (개발지식을 위한 설명) POSIX setenv(이름, 값, 덮어쓰기=1). 이후 resolve_cpu 가 이 값을 읽는다.
    if (available.size() > 1) {
        CPU_CLR(chosen, &mask);  // (개발지식을 위한 설명) HID CPU 비트를 지운 mask 를 main 스레드에 다시 설정한다.
        if (sched_setaffinity(0, sizeof mask, &mask) != 0) throw std::runtime_error("set app CPU affinity failed");
    }
    return chosen;
#else
    return -1;
#endif
}

/*
 * (앱으로서 설명) 생성자는 이 adapter 가 버스에서 받을 메시지 5종을 등록하고 서비스 스레드를 띄운다. BlueZ 는 아직 건드리지 않는다.
 * (개발지식을 위한 설명) 구독 등록은 반드시 조립 단계(App 생성자 안)에서만 한다. 버스는 dispatch 중에 락 없이 handler 표를 읽기 때문이다.
 * (언어/문법 설명) 멤버 초기화 목록(: bus_(bus), options_(std::move(options))): 참조·const 멤버는 여기서만 초기화할 수 있다.
 *   [this](const msg::X& m) { ... } 는 this 포인터를 캡처한 람다. 객체가 버스보다 먼저 사라지면 매달린 포인터가 되므로
 *   App 이 버스를 adapter 보다 오래 살게 조립한다.
 */
HidAdapter::HidAdapter(bus::Bus& bus, HidOptions options) : bus_(bus), options_(std::move(options)) {
    // (언어/문법 설명) subscribe<msg::HidControl>: 템플릿 인자로 메시지 타입을 지정한다. 버스는 typeid 로 handler 를 찾는다.
    bus_.subscribe<msg::HidControl>([this](const msg::HidControl& message) {
        push(message.action == msg::HidControl::Action::Start ? Command::Start : Command::Stop);  // (언어/문법 설명) 삼항 연산자 조건 ? A : B.
    });
    bus_.subscribe<msg::SubmitSequence>([this](const msg::SubmitSequence& message) { on_submit(message); });
    bus_.subscribe<msg::CancelSequence>([this](const msg::CancelSequence& message) { on_cancel(message.id); });
    bus_.subscribe<msg::CursorCheckResult>([this](const msg::CursorCheckResult& message) { on_cursor_result(message); });
    bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) {
        // 엔진 스레드를 막지 않게 취소 표시와 종료 명령만 넘긴다. 해제·등록 해제는 서비스 스레드가 한다.
        on_cancel();
        push(Command::Quit);
    });
    service_ = std::thread(&HidAdapter::service_main, this);  // (언어/문법 설명) 멤버 함수 포인터 + this 로 스레드 시작: 새 스레드에서 this->service_main() 이 실행된다.
}

HidAdapter::~HidAdapter() { stop(); }  // (언어/문법 설명) 소멸자에서 stop() 을 불러 스레드를 join 한다(join 안 된 std::thread 가 소멸하면 std::terminate).

void HidAdapter::stop() {
    push(Command::Quit);
    if (service_.joinable()) service_.join();  // (언어/문법 설명) joinable(): 아직 join 하지 않은 실행 스레드가 있으면 true. 두 번째 stop() 호출을 안전하게 만든다.
}

// on_submit 은 시퀀스를 검증해 실행기에 넘기고, 넘기지 못하면 그 자리에서 결과를 냅니다(엔진 스레드).
// 순서는 옛 경로와 같다: 검증(실패면 failed) → 서비스 확인 → 실행 중이면 busy.
// 검증은 순수 계산이라 엔진 스레드에서 해도 짧고, 잘못된 시퀀스가 실행 스레드까지 가지 않게 한다.
void HidAdapter::on_submit(const msg::SubmitSequence& message) {
    const int total = message.steps.is_array() ? static_cast<int>(message.steps.size()) : 0;  // (언어/문법 설명) static_cast<int>: size_t → int 명시적 변환.
    std::vector<common::CompiledStep> steps;
    // (언어/문법 설명) try/catch: validate_sequence 가 던진 예외(잘못된 시퀀스)를 잡아 failed 결과로 바꾼다. 예외가 계층 밖으로 새지 않게.
    try {
        steps = common::validate_sequence(message.steps);
    } catch (const std::exception& error) {  // (언어/문법 설명) const std::exception& 로 잡으면 모든 표준 예외를 복사 없이 받는다. what() 이 메시지.
        bus_.publish(finished(message, msg::SequenceStatus::Failed, total, error.what()));
        return;
    }
    std::lock_guard lock(worker_mutex_);  // (언어/문법 설명) lock_guard: 생성 때 잠그고 스코프 끝에서 자동으로 푼다(RAII). C++17 CTAD 로 <std::mutex> 를 생략했다.
    if (!worker_) {
        bus_.publish(finished(message, msg::SequenceStatus::Failed, total, "HID 서비스가 실행 중이어야 합니다."));
        return;
    }
    HidJob job;
    job.id = message.id;
    job.owner = message.owner;
    job.steps = std::move(steps);
    job.jitter = message.jitter;
    // seed 는 옛 경로처럼 현재 epoch ns 다. jitter 가 꺼지면 결과의 seed 는 0 이다.
    // (언어/문법 설명) system_clock::now().time_since_epoch() 를 나노초로 바꿔 count() 로 정수를 얻는다.
    job.seed = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
    job.verify_cursor = options_.verify_cursor;
    if (!worker_->submit(std::move(job)))  // (앱으로서 설명) 실행 중이면 submit 이 false → 즉시 busy 결과. 판단 계층은 busy 를 받고 다음 Tick 에 다시 판단한다.
        bus_.publish(finished(message, msg::SequenceStatus::Busy, total, "another sequence is running"));
}

void HidAdapter::on_cancel(std::optional<std::int64_t> id) {
    std::lock_guard lock(worker_mutex_);
    if (worker_) worker_->cancel(id);
}

void HidAdapter::on_cursor_result(const msg::CursorCheckResult& message) {
    std::lock_guard lock(worker_mutex_);
    if (worker_) worker_->cursor_result(message.sequence_id, message.step, message.confirmed, message.detail);
}

// (개발지식을 위한 설명) 전형적인 생산자 쪽 코드: 락 안에서 큐에 넣고, 락을 푼 뒤 notify 한다(깨어난 스레드가 곧바로 락을 잡을 수 있게).
void HidAdapter::push(Command command) {
    {  // (언어/문법 설명) 중괄호 블록으로 lock_guard 의 수명(=잠금 범위)을 좁힌다.
        std::lock_guard lock(command_mutex_);
        if (quit_requested_) return;
        if (command == Command::Quit) quit_requested_ = true;
        commands_.push_back(command);
    }
    command_wake_.notify_one();
}

// service_main 은 서비스 스레드 본체로, 명령을 처리하고 0.5초마다 HidStatus 를 냅니다.
// 명령 대기와 상태 폴링 주기를 한 번의 timed wait 로 겸한다(Python BluetoothService.worker 와 같다).
// Quit 이면 HID 를 멈추고 마지막 상태(running=false)를 낸 뒤 끝난다.
/*
 * (앱으로서 설명) 서비스 스레드의 무한 루프. 명령(Start/Stop/Quit)을 처리하고, 명령이 없어도 0.5초마다 HidStatus 를 낸다.
 *   연결 탭의 "키보드 구독됨/마우스 구독됨" 표시와 판단 계층의 "BLE 미연결이면 입력 거부" 판단이 이 주기 상태에 의존한다.
 * (개발지식을 위한 설명) wait_for(lock, 시간, 조건): 조건이 참이 되거나 시간이 지날 때까지 잔다. 거짓 깨움(spurious wakeup)이
 *   있어도 조건 람다를 다시 확인하므로 안전하다. 하나의 대기로 "명령 대기" 와 "주기 타이머" 를 겸하는 간단한 이벤트 루프다.
 * (언어/문법 설명) for (;;) 는 무한 루프. std::unique_lock 은 condition_variable 이 잠금을 풀고 다시 잡아야 하므로 lock_guard 대신 쓴다.
 */
void HidAdapter::service_main() {
    bool requested = false;
    bool running = false;
    std::chrono::steady_clock::time_point next_attempt{};
    for (;;) {
        std::optional<Command> command;
        {
            std::unique_lock lock(command_mutex_);
            command_wake_.wait_for(lock, kStatusPeriod, [&] { return !commands_.empty(); });  // (언어/문법 설명) [&] 는 주변 변수를 참조로 캡처하는 람다. 여기선 commands_(this 를 통해)를 본다.
            if (!commands_.empty()) {
                command = commands_.front();
                commands_.pop_front();
            }
        }
        // (언어/문법 설명) optional 과 값의 == 비교: command 가 비어 있으면 어떤 Command 와도 같지 않다(그래서 명령 없음 = 상태만 발행).
        try {
            if (command == Command::Start) {
                requested = true;
                next_attempt = {};
            } else if (command == Command::Stop || command == Command::Quit) {
                requested = false;
                stop_service();
            }
            if (requested && !running && std::chrono::steady_clock::now() >= next_attempt) {
                start_service();
                next_attempt = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            }
            running = publish_status();
        } catch (const std::exception& error) {
            log(std::string("BLE 오류: ") + error.what());
        }
        if (command == Command::Quit) return;
    }
}

// start_service 는 전송과 실행기를 만듭니다(서비스 스레드). 이미 실행 중이면 그대로 둔다.
// 전송이 죽어 있으면(bluetoothd 재시작 등으로 running=false) 정리 뒤 다시 만든다(Python start 명령과 같다).
// 실패하면 last_error_ 와 "BLE 오류" 로그로 알리고 HID 는 꺼진 채로 둔다.
/*
 * (앱으로서 설명) "블루투스 연결 / 광고" 버튼의 실제 일. 전송(BlueZ 또는 모의)을 만들고 그 위에 실행기를 만든다.
 *   만든 뒤 "BLE 광고 시작: 노트북에서 Pi5-ABS-HID를 페어링하세요." 로그가 UI 로그 창에 뜬다.
 * (개발지식을 위한 설명) 객체를 지역 변수로 다 만든 뒤 마지막에 락을 잡고 멤버로 옮긴다(commit 단계). 중간에 예외가 나면
 *   지역 unique_ptr 이 알아서 정리되어 반쯤 만들어진 상태가 멤버에 남지 않는다(강한 예외 보장에 가까운 패턴).
 * (언어/문법 설명) std::make_unique<T>(...): new 없이 unique_ptr 을 만든다. 람다를 std::function 콜백으로 넘긴다.
 */
void HidAdapter::start_service() {
    bool running = false;
    if (transport_ && worker_) running = transport_->status().value("running", false);  // (언어/문법 설명) json::value(키, 기본값): 키가 없으면 기본값을 돌려준다(Python dict.get 과 같다).
    if (!running) {
        stop_service();
        try {
            std::unique_ptr<Transport> transport;
            if (options_.simulate) transport = std::make_unique<SimulatedTransport>();
            else transport = make_bluez_transport(options_.adapter, options_.device_name,
                                                  [this](std::string line) { log(std::move(line)); });  // (언어/문법 설명) 람다를 LogFn(std::function)으로 넘긴다. Bluez 의 GLib 스레드에서 불려도 log() 는 publish 만 하므로 안전하다.
            HidWorker::CursorCheckFn on_cursor_check;
            if (options_.verify_cursor)
                on_cursor_check = [this](msg::CursorCheckRequest request) { bus_.publish(std::move(request)); };
            // (개발지식을 위한 설명) HidWorker 생성자는 실행 스레드의 CPU 고정이 끝날 때까지 기다리고, 실패하면 예외 → 아래 catch → last_error_.
            auto worker = std::make_unique<HidWorker>(
                *transport, resolve_cpu(options_),
                [this](msg::SequenceFinished result) { bus_.publish(std::move(result)); }, std::move(on_cursor_check));
            std::lock_guard lock(worker_mutex_);
            transport_ = std::move(transport);
            worker_ = std::move(worker);
            last_error_.clear();
        } catch (const std::exception& error) {
            last_error_ = error.what();
            log(std::string("BLE 오류: ") + error.what());
            return;
        }
    }
    log("BLE 광고 시작: 노트북에서 " + options_.device_name + "를 페어링하세요.");
}

// stop_service 는 실행기와 전송을 없앱니다(서비스 스레드).
// 실행기를 먼저 없애야 실행 중 시퀀스가 취소·해제 보고서를 보낸 뒤(취소 결과가 나간 뒤) 전송이 사라진다.
// 포인터는 락 안에서 빼고 소멸은 락 밖에서 해, 엔진 스레드의 handler 가 소멸(수 초)을 기다리지 않게 한다.
// (개발지식을 위한 설명) 소멸 순서가 중요하다: 실행기(키 해제 보고서를 보냄) → 전송(BlueZ 등록 해제). 반대로 하면 해제 보고서를 보낼 곳이 없다.
void HidAdapter::stop_service() {
    std::unique_ptr<HidWorker> worker;
    std::unique_ptr<Transport> transport;
    {
        std::lock_guard lock(worker_mutex_);
        worker = std::move(worker_);  // (언어/문법 설명) unique_ptr 이동: 멤버는 nullptr 이 되고 소유권이 지역 변수로 넘어온다.
        transport = std::move(transport_);
    }
    worker.reset();  // (언어/문법 설명) reset(): 지금 바로 delete(소멸자 실행). 락 밖이라 엔진 스레드의 on_submit 이 기다리지 않는다.
    transport.reset();
}

// publish_status 는 전송 상태를 HidStatus 로 바꿔 냅니다(서비스 스레드).
// running·keyboard·absolute_mouse 는 판단 계층이 입력 가능 여부에 쓰므로 필드로 두고, 나머지 키는 detail 에 그대로 담는다.
// 전송이 없으면 running=false 인 빈 상태다(Python 의 빈 dict).
// (앱으로서 설명) HidStatus.running/keyboard/absolute_mouse 는 InputArbiter::check_run 이 'BLE 가 연결·구독됐나' 를 볼 때 쓰인다.
bool HidAdapter::publish_status() {
    msg::HidStatus status;
    status.adapter = options_.adapter;
    status.error = last_error_;
    // transport_·worker_ 는 이 스레드만 바꾸므로 읽을 때 락이 필요 없다.
    if (transport_ && worker_) {
        auto values = transport_->status();
        status.running = values.value("running", false);
        status.keyboard = values.value("keyboard", false);
        status.absolute_mouse = values.value("absolute_mouse", false);
        status.io_cpu = worker_->cpu();
        for (const char* key : {"running", "keyboard", "absolute_mouse"}) values.erase(key);  // (언어/문법 설명) 초기화 목록 { ... } 을 도는 범위 기반 for. erase 로 필드로 옮긴 키를 detail 에서 뺀다.
        status.detail = std::move(values);
    }
    const bool running = status.running;
    bus_.publish(std::move(status));
    return running;
}

void HidAdapter::log(std::string text) { bus_.publish(msg::LogLine{std::move(text), kLogSource}); }  // (언어/문법 설명) msg::LogLine{문구, 출처} 집합체 초기화.

}  // namespace pi::adapters
