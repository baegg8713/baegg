/*
 * [파일 개요] hid_worker.cpp
 * (앱으로서 설명) 시퀀스 한 건을 실제 키·마우스 보고서 흐름으로 "연주" 하는 코드다. 예를 들어 사냥 우클릭은
 *   goto(x,y) → (커서 확인) → click 오른쪽(120ms 누름) → 35ms 쉼, 전투 퇴각은 keyboard ESC → wait → click → keyboard ENTER 이다.
 *   결과(SequenceResult)에는 보고서마다 시작/끝 시각·수락 여부·CPU 번호, 대기마다 요청/실측 ms 가 남아 진단 기록(trace)에 쓰인다.
 * (개발지식을 위한 설명) 이 파일의 중요한 기법
 *   - 예외를 제어 흐름 신호로 사용: Cancelled / CursorUnconfirmed 를 던져 깊은 대기 지점에서 한 번에 빠져나와 execute 의 catch 로 모은다.
 *   - 항상 해제(always-release): try/catch 뒤 무조건 release() 를 불러 어떤 종료 경로에서도 키가 눌린 채 남지 않게 한다.
 *   - 취소 가능한 대기: condition_variable::wait_until(마감 시각, 조건) 으로 자고 cancel() 이 notify 로 깨운다.
 *   - CPU 고정: pthread_setaffinity_np 로 실행 스레드를 한 코어에 묶고 sched_getcpu 로 확인한다.
 *   - 단조 시계(steady_clock): 측정·대기는 NTP 로 시스템 시각이 바뀌어도 흔들리지 않는 시계로 한다.
 * (언어/문법 설명) 지역 람다 여러 개(report/keyboard_report/release/key/timed_wait/confirm_cursor)가 [&] 로 execute 의 지역 상태를 공유하는
 *   "함수 안의 작은 함수들" 구조, 제네릭 람다(auto 매개변수), 구조적 바인딩(const auto [x, y]), std::promise/future 가 등장한다.
 */
// HID 시퀀스 실행 구현입니다(HidWorker).
// 전용 스레드가 지정 CPU 에 고정된 채 대기·키 누름·마우스 이동/클릭·해제 보고서를 Transport 로 순서대로 보낸다.
// 실행이 끝나면(완료·취소·실패·커서 미확인) 눌린 키와 버튼을 모두 해제하고, 보고서·단계·대기 기록을 담은 결과를 낸다.
// verify_cursor 가 켜져 있으면 goto 뒤 첫 입력 전에 CursorCheckRequest 를 내보내 화면 adapter 의 확인을 기다린다.
// 원본 legacy/native/hid_worker.cpp 의 execute 와 수치·순서·문장이 같다.
#include "adapters/hid/hid_worker.hpp"

#include <algorithm>
#include <cmath>
#include <random>  // (언어/문법 설명) <random>: 난수 엔진(mt19937_64)과 분포(uniform_real_distribution).
#include <stdexcept>
#include <system_error>  // (언어/문법 설명) std::system_error: OS 오류 코드(errno 류)를 담는 예외.
#ifdef __linux__
#include <pthread.h>  // (개발지식을 위한 설명) pthread.h: pthread_self, pthread_setaffinity_np(np = non-portable, GNU 확장) 등 스레드 API.
#include <sched.h>
#endif

namespace pi::adapters {
namespace {

// Clock 은 대기·측정에 쓰는 단조 시계입니다.
// 시스템 시각 변경(NTP 보정)에 대기 시간이 흔들리지 않게 하려고 steady_clock 을 쓴다(completed_mono 도 이 시계).
using Clock = std::chrono::steady_clock;  // (언어/문법 설명) 파일 내부 별칭. Clock::now() 로 단조 시각을 얻는다.

// 누름·해제 사이의 고정 시간(ms)입니다.
// 너무 짧으면 Windows·게임이 누름을 놓치므로 keyboard 는 100ms, click 은 120ms 동안 누르고,
// 해제 뒤 35ms 를 두어 연속 입력이 하나로 합쳐지지 않게 한다(common/sequence.hpp 와 같은 값).
// kCursorSettleMs(40ms)는 커서 위치가 확인된 뒤 클릭·키 입력 전에 두는 여유다.
// (앱으로서 설명) 값의 원본은 common/sequence.hpp 다. 시퀀스 정의(common)와 실행기가 같은 수치를 쓰도록 한 곳에서 가져온다.
constexpr int kKeyHoldMs = common::kKeyPulseMs;
constexpr int kMouseHoldMs = common::kMousePulseMs;
constexpr int kReleaseGapMs = common::kReleaseGapMs;
constexpr int kCursorSettleMs = 40;

// kCursorTimeout 은 커서 확인 답을 기다리는 최대 시간(1.2초)입니다.
// 화면 판독이 멈춰도 시퀀스가 무한정 서지 않게 하고, 넘으면 cursor_unconfirmed 로 끝낸다.
constexpr auto kCursorTimeout = std::chrono::milliseconds(1200);

// Cancelled 는 cancel·소멸로 실행이 중단됐음을 알리는 예외입니다.
// 대기 지점 어디서든 즉시 빠져나와 execute 의 catch 에서 status=cancelled 로 구분해 기록하려고 존재합니다.
/*
 * (개발지식을 위한 설명) 예외를 '오류' 가 아니라 '중단 신호' 로 쓰는 패턴. wait() 는 실행 중 수십 곳에서 불리는데,
 *   취소되면 어디서든 throw Cancelled() 하나로 for 루프 전체를 빠져나와 execute 의 catch(const Cancelled&) 에 도착한다.
 *   반환값으로 매 호출마다 '취소됐나' 를 확인·전파하는 것보다 코드가 짧고 빠뜨릴 위험이 없다.
 * (언어/문법 설명) std::runtime_error 를 상속하면 catch (const std::exception&) 로도 잡힌다. 그래서 catch 순서가 중요하다:
 *   더 구체적인 Cancelled·CursorUnconfirmed 를 먼저, 일반 std::exception 을 마지막에 둔다(execute 끝부분 참고).
 */
class Cancelled : public std::runtime_error {
public:
    Cancelled() : std::runtime_error("sequence cancelled") {}  // (언어/문법 설명) 기반 클래스 생성자에 메시지를 넘기는 멤버 초기화 목록.
};

// CursorUnconfirmed 는 goto 뒤 화면에서 커서 위치를 확인하지 못했음을 알리는 예외입니다.
// 엉뚱한 위치를 클릭하기 전에 멈추고, 일반 실패와 구분해 판단 계층이 재시도를 정하게 하려는 것입니다.
class CursorUnconfirmed : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;  // (언어/문법 설명) 상속 생성자(using Base::Base): runtime_error 의 생성자(string 받기)를 그대로 물려받는다.
};

// pin_thread 는 호출한 스레드를 논리 CPU 하나에 고정하고 그 번호를 돌려줍니다.
// 입력 타이밍이 앱의 다른 스레드와 경합하지 않게 하려는 것입니다(reserve_input_cpu 가 그 CPU 를 앱에서 비운다).
// selected<0 이면 지금 허용된 CPU 중 번호가 가장 큰 것을 고른다. 고정 후 native_cpu 로 실제 위치를 다시 확인하고,
// 어느 단계든 실패하면 예외를 던져 HID 시작 자체를 실패시킨다(조용히 고정 없이 돌지 않게).
/*
 * (앱으로서 설명) HidWorker 생성 직후 실행 스레드 안에서 한 번 불린다. 고정이 실패하면 "블루투스 연결" 자체가 실패로 표시된다.
 * (개발지식을 위한 설명) pthread_getaffinity_np 로 허용 CPU 를 읽고, pthread_setaffinity_np 로 그 스레드만 CPU 하나에 묶는다.
 *   프로세스 mask 에서 뺀 CPU 라도 스레드 단위로 다시 넓힐 수 있다는 Linux 동작을 이용한다(아래 기존 주석 참고).
 *   pthread_* 함수는 errno 대신 오류 번호를 반환값으로 돌려주므로 system_error(번호, generic_category()) 로 감싼다.
 */
int pin_thread(int selected) {
#ifdef __linux__
    if (selected < 0) {
        cpu_set_t allowed;
        const int error = pthread_getaffinity_np(pthread_self(), sizeof allowed, &allowed);
        if (error) throw std::system_error(error, std::generic_category(), "read HID affinity");
        for (int cpu = CPU_SETSIZE - 1; cpu >= 0; --cpu) {  // (언어/문법 설명) CPU_SETSIZE(보통 1024)부터 거꾸로 훑어 가장 큰 허용 번호를 찾는다.
            if (CPU_ISSET(cpu, &allowed)) {
                selected = cpu;
                break;
            }
        }
    }
    if (selected < 0 || selected >= CPU_SETSIZE) throw std::invalid_argument("invalid HID CPU");
    cpu_set_t target;
    CPU_ZERO(&target);
    CPU_SET(selected, &target);
    // Linux 에서는 프로세스가 줄여 둔 affinity 밖의 CPU 로도 스레드 단위로 다시 넓힐 수 있다.
    // 그래서 reserve_input_cpu 가 앱에서 뺀 CPU 에도 여기서 고정된다(cgroup cpuset 이 막지 않는 한).
    const int error = pthread_setaffinity_np(pthread_self(), sizeof target, &target);
    if (error)
        throw std::system_error(error, std::generic_category(), "pin HID thread to CPU " + std::to_string(selected));
#else
    throw std::runtime_error("thread affinity is unavailable on this OS");
#endif
    // setaffinity 직후 스레드가 이미 대상 CPU 로 옮겨져 있어야 한다. 아니면 고정이 적용되지 않은 것으로 본다.
    if (native_cpu() != selected) throw std::runtime_error("HID CPU pin verification failed");
    return selected;
}

// elapsed_ms 는 start 부터 지금까지의 경과 시간을 밀리초(소수)로 돌려줍니다.
// 결과 기록의 start_ms·end_ms·measured_ms 를 모두 같은 단조 시계·단위로 남기려는 것입니다.
double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();  // (언어/문법 설명) duration<double, std::milli>: 소수 밀리초 단위의 시간 간격. count() 로 double 을 얻는다.
}

}  // namespace

// native_cpu 는 현재 스레드가 실행 중인 논리 CPU 번호를 돌려줍니다.
// 고정이 실제로 지켜지는지 보고서마다 기록하려는 것입니다. 지원하지 않는 OS 는 -1(pin_thread 검증이 실패한다).
int native_cpu() {
#ifdef __linux__
    return sched_getcpu();  // (개발지식을 위한 설명) sched_getcpu(): glibc 함수. 호출 순간 이 스레드가 돌고 있는 CPU 번호.
#else
    return -1;
#endif
}

/*
 * (개발지식을 위한 설명) 생성자 ↔ 새 스레드 사이 '준비 완료' 핸드셰이크. promise 를 새 스레드에 넘기고 future.get() 으로 기다린다.
 *   새 스레드가 set_value(cpu) 하면 생성자가 그 값을 받고, set_exception 하면 get() 이 그 예외를 다시 던진다.
 *   이 덕분에 "다른 스레드에서 난 오류" 를 생성자 호출자에게 평범한 예외로 돌려줄 수 있다.
 * (언어/문법 설명) catch (...) 는 모든 예외를 잡고, 빈 throw; 는 잡은 예외를 그대로 다시 던진다.
 *   다시 던지기 전에 join 하는 이유: joinable 한 std::thread 가 소멸하면 프로그램이 std::terminate 로 죽는다.
 */
HidWorker::HidWorker(Transport& transport, int cpu, FinishedFn on_finished, CursorCheckFn on_cursor_check)
    : transport_(transport), on_finished_(std::move(on_finished)), on_cursor_check_(std::move(on_cursor_check)) {
    std::promise<int> ready;
    auto result = ready.get_future();
    thread_ = std::thread(&HidWorker::run, this, cpu, std::move(ready));  // (언어/문법 설명) promise 는 복사 불가라 std::move 로 스레드 인자에 넘긴다.
    // 실패하면 이미 끝난 스레드를 join 한 뒤 다시 던진다(joinable 스레드가 남아 terminate 되지 않게).
    try {
        cpu_ = result.get();
    } catch (...) {
        thread_.join();
        throw;
    }
}

// (앱으로서 설명) HID 중지·앱 종료 때 불린다. 실행 중 시퀀스는 다음 대기 지점에서 Cancelled → release() → cancelled 결과를 내고 끝난다.
HidWorker::~HidWorker() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = cancelled_ = true;  // (언어/문법 설명) 연쇄 대입: cancelled_ = true 를 먼저 하고 그 값을 stopping_ 에 대입.
    }
    wake_.notify_all();  // (언어/문법 설명) notify_all: 이 조건 변수에서 자는 모든 스레드를 깨운다(여기선 실행 스레드 하나).
    thread_.join();
}

// (앱으로서 설명) HidAdapter::on_submit(엔진 스레드)에서 불린다. 기다리지 않고 바로 true/false 를 돌려준다.
bool HidWorker::submit(HidJob job) {
    {
        std::lock_guard lock(mutex_);
        if (active_) return false;
        active_id_ = job.id;
        pending_ = Pending{std::move(job), Clock::now()};  // (언어/문법 설명) optional 에 값 대입. Pending{...} 은 집합체 초기화.
        active_ = true;
        cancelled_ = false;
    }
    wake_.notify_one();
    return true;
}

// (앱으로서 설명) 화면 adapter 가 노트북 송신기에게 커서 위치를 물어 본 결과(CursorCheckResult)가 엔진 스레드를 거쳐 여기로 온다.
void HidWorker::cursor_result(std::int64_t id, int step, bool confirmed, std::string detail) {
    {
        std::lock_guard lock(mutex_);
        if (!cursor_check_ || cursor_check_->id != id || cursor_check_->step != step) return;  // (언어/문법 설명) optional 의 -> 는 안에 든 값의 멤버 접근(값이 있을 때만 안전, 그래서 앞에서 !cursor_check_ 를 먼저 본다).
        cursor_check_->confirmed = confirmed;
        cursor_check_->detail = std::move(detail);
    }
    wake_.notify_all();
}

void HidWorker::cancel(std::optional<std::int64_t> id) {
    {
        std::lock_guard lock(mutex_);
        if (id && (!active_ || active_id_ != *id)) return;
        cancelled_ = true;
    }
    wake_.notify_all();
}

// run 은 실행 스레드 본체로, CPU 고정 결과를 생성자에 알린 뒤 작업을 하나씩 받아 실행합니다.
// 고정을 이 스레드 안에서 해야 pthread_self 기준으로 실행 스레드만 고정되기 때문입니다.
// stopping_ 이 서고 남은 작업이 없으면 끝난다. 남은 작업이 있으면 실행하되 cancelled_ 가 이미 true 라 곧 취소·해제된다
// (그래서 소멸 직전에 받은 제출도 결과를 정확히 한 번 낸다).
/*
 * (개발지식을 위한 설명) 실행 스레드 본체 = 고전적인 '작업 대기 루프'.
 *   wake_.wait(lock, 조건) 은 조건이 참이 될 때까지 락을 풀고 잤다가, 깨면 락을 다시 잡고 조건을 확인한다.
 *   작업을 꺼낸 뒤 lock.unlock() 하고 execute 를 하는 것이 중요하다. 실행 중에도 cancel/cursor_result 가 락을 잡을 수 있어야 하기 때문.
 * (언어/문법 설명) std::current_exception(): 지금 처리 중인 예외를 exception_ptr 로 붙잡아 다른 스레드로 넘길 수 있게 한다.
 */
void HidWorker::run(int cpu, std::promise<int> ready) {
    try {
        ready.set_value(pin_thread(cpu));
    } catch (...) {
        ready.set_exception(std::current_exception());
        return;
    }
    for (;;) {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return stopping_ || pending_.has_value(); });  // (언어/문법 설명) has_value(): optional 에 값이 있는지.
        if (!pending_) return;
        auto pending = std::move(*pending_);  // (언어/문법 설명) *pending_ 로 꺼낸 값을 move 해 지역 변수로 가져온다(복사 없이).
        pending_.reset();
        lock.unlock();
        execute(pending);
    }
}

// wait 는 주어진 밀리초 동안 자되, 취소되면 즉시 Cancelled 를 던집니다.
// sleep 대신 조건 변수로 자는 이유는 cancel 이 긴 wait(최대 1시간) 중에도 바로 멈추게 하려는 것입니다.
// milliseconds<=0 이면 취소 여부만 확인하는 검사 지점으로 쓰인다(execute 의 단계 시작마다 wait(0)).
/*
 * (앱으로서 설명) 시퀀스의 모든 '기다림'(키 누름 유지 100ms, 클릭 120ms, 뗀 뒤 35ms, wait 단계, 글자 간격)이 이 함수를 지난다.
 *   그래서 사용자가 "입력 중지" 를 누르거나 전투 감시(16초)가 걸리면 늦어도 즉시 시퀀스가 멈춘다.
 * (개발지식을 위한 설명) sleep_for 는 중간에 깨울 수 없다. wait_until(lock, deadline, pred) 는 pred 가 참이 되면(=취소) 즉시 true 로 돌아온다.
 *   절대 마감 시각(deadline)을 쓰면 거짓 깨움이 여러 번 와도 총 대기 시간이 늘어나지 않는다.
 * (언어/문법 설명) duration_cast: double 밀리초 duration 을 시계의 정수 tick 단위(Clock::duration)로 변환한다.
 */
void HidWorker::wait(double milliseconds) {
    std::unique_lock lock(mutex_);
    if (cancelled_) throw Cancelled();
    if (milliseconds <= 0) return;
    auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(
                                       std::chrono::duration<double, std::milli>(milliseconds));
    if (wake_.wait_until(lock, deadline, [&] { return cancelled_; })) throw Cancelled();
}

// execute 는 시퀀스 하나를 실행하고, 끝나면 모든 입력을 해제한 뒤 결과를 한 번 냅니다.
// 어떤 경로로 끝나도(완료·취소·커서 미확인·전송 실패) 키·버튼이 눌린 채 남지 않게 하려는 것이 핵심 제약입니다.
// 결과 status: completed / cancelled / cursor_unconfirmed / failed. 해제 보고서가 실패하면 completed·cursor_unconfirmed 도
// failed 로 바뀐다. 실행 스레드에서만 불린다.
/*
 * (앱으로서 설명) 시퀀스 하나 실행의 전부. 단계별 처리:
 *   Goto      : 데스크톱 픽셀 → 0..32767 절대좌표 → 마우스 보고서(누른 버튼 유지 = 드래그 가능). verify_cursor 면 '미확인 커서' 로 표시.
 *   Click     : 버튼 비트 켠 보고서 → 120ms → 끈 보고서 → 35ms.
 *   Keyboard  : 키 조합 누름 → 100ms → 뗌 → 35ms.     KeyboardString: 글자마다 타건(한글은 두벌식 자모 키 순서), 글자 사이 interval.
 *   KeyDown/KeyUp, MouseDown/MouseUp : 누른 채 유지/해제(held_keys, mouse[0]).     Wait: 지터를 더한 대기.     Release: 모두 해제.
 *   누름을 일으키는 단계 직전에 '미확인 커서' 가 있으면 confirm_cursor 로 화면 확인을 먼저 받는다(엉뚱한 곳 클릭 방지).
 * (개발지식을 위한 설명) held 플래그는 "상대가 지금 눌림 상태라고 믿고 있을 수 있는가" 를 추적한다. 전송 실패가 났더라도
 *   상대가 이미 받았을 가능성을 고려해 보내기 '전에' held 를 올린다(보수적으로 해제를 시도하도록).
 * (언어/문법 설명) 람다들이 [&] 로 지역 변수(result, mouse, held_keys...)를 참조 캡처한다. 람다는 execute 안에서만 쓰이므로 매달린 참조 걱정이 없다.
 */
void HidWorker::execute(const Pending& pending) {
    const auto& job = pending.job;
    const auto started = Clock::now();
    // 같은 seed 로 같은 지터를 재현할 수 있게 결과에 seed 를 남긴다.
    std::mt19937_64 random(job.seed);  // (언어/문법 설명) mt19937_64: 64비트 메르센 트위스터 난수 엔진. 같은 seed 면 같은 수열.
    // 지터 계수 0.1~1.0 을 아래에서 /10 하므로, 대기는 기본값의 +1%~+10% 로 늘어난다(줄지는 않는다).
    std::uniform_real_distribution<double> jitter_factor(.1, 1.0);  // (언어/문법 설명) 균등 실수 분포 [0.1, 1.0). jitter_factor(random) 처럼 엔진을 넣어 호출한다.
    msg::SequenceResult result;
    result.status = msg::SequenceStatus::Completed;
    result.steps_total = static_cast<int>(job.steps.size());
    result.seed = job.jitter ? job.seed : 0;
    result.io_cpu = native_cpu();
    result.queue_ms = elapsed_ms(pending.queued);
    Json timings = Json::array(), waits = Json::array();  // (언어/문법 설명) Json::array(): 빈 JSON 배열. 한 선언에 두 변수를 만든다.
    // 상대(노트북)가 지금 눌려 있다고 알고 있을 수 있는지다. 해제 보고서를 보낼지 판단하는 데 쓴다.
    bool keyboard_held = false, mouse_held = false;
    // keydown 으로 누른 채 유지 중인 modifier 와 키다. keyboard·keyboard_string 의 일시 입력은 여기에 더하지 않는다.
    std::uint8_t modifiers = 0;
    std::vector<std::uint8_t> held_keys;
    // 마지막 절대좌표 보고서다. [0]=누른 채인 버튼 비트, [1..4]=현재 위치. 버튼 보고서는 이 위치를 그대로 싣는다.
    Mouse mouse{};  // (언어/문법 설명) Mouse mouse{}: 값 초기화(value-initialization)로 5바이트 모두 0.
    // verify_cursor 일 때 goto 뒤 아직 화면으로 확인하지 못한 위치(데스크톱 픽셀)다.
    std::optional<std::pair<int, int>> unconfirmed_cursor;  // (언어/문법 설명) optional<pair<int,int>>: '확인할 좌표가 있음/없음' 과 그 좌표를 함께 표현.
    int completed = 0;

    // report 는 보고서 하나를 보내고 시간·수락 여부·CPU 를 기록하며, 수락되지 않으면 예외로 실행을 멈춘다.
    // step 은 실행 중인 단계 번호(failed_step 값)이고, 시퀀스가 끝난 뒤의 마지막 해제에서는 비어 있다(옛 JSON 의 null).
    // accepted 는 로컬 D-Bus 가 신호를 받았다는 뜻이지 노트북이 입력을 받았다는 확인이 아니다.
    // (언어/문법 설명) 제네릭 람다: auto send 매개변수 덕분에 서로 다른 람다 타입을 템플릿처럼 받는다(C++14). send() 가 실제 전송 호출이다.
    auto report = [&](const char* channel, bool pressed, auto send) {
        const auto start = elapsed_ms(started);
        const bool accepted = send();
        result.reports.push_back(msg::HidReport{result.failed_step, channel, pressed, start,
                                                elapsed_ms(started), accepted, native_cpu()});
        if (!accepted) throw std::runtime_error(std::string(channel) + " HID report not accepted by transport");
    };
    // keyboard_report 는 유지 중인 키·modifier 에 extra 를 더한 키보드 보고서를 만들어 보냅니다.
    // 6키 롤오버 보고서라 합쳐서 7개 이상이면 보낼 수 없으므로 거부한다.
    auto keyboard_report = [&](const common::KeyCombo& extra = {}) {  // (언어/문법 설명) 람다 매개변수의 기본 인자 = {} (빈 KeyCombo). keyboard_report() 처럼 인자 없이도 부를 수 있다.
        Keyboard bytes{};
        bytes[0] = modifiers | extra.modifiers;
        auto keys = held_keys;
        for (auto key : extra.keys)
            if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);  // (언어/문법 설명) std::find: 범위에서 값을 찾아 반복자 반환, 없으면 end(). 중복 키 방지.
        if (keys.size() > 6) throw std::invalid_argument("too many held keys");
        // bytes[1] 은 예약 바이트라 0 으로 두고 키는 [2] 부터 채운다.
        std::copy(keys.begin(), keys.end(), bytes.begin() + 2);  // (언어/문법 설명) std::copy(시작, 끝, 대상): 범위 복사. bytes.begin() + 2 는 배열의 [2] 위치 반복자.
        const bool pressed = bytes[0] || !keys.empty();
        // 보내기 전에 먼저 held 로 표시한다. 전송이 실패해도 상대가 눌림을 받았을 수 있으므로 해제를 시도하게 한다.
        keyboard_held |= pressed;  // (언어/문법 설명) |= 는 bool 에도 쓸 수 있다: 하나라도 참이면 참(OR 누적).
        report("keyboard", pressed, [&] { return transport_.keyboard(bytes); });
        keyboard_held = pressed;
    };
    // mouse_report 는 현재 위치에 주어진 버튼 비트를 실은 절대좌표 보고서를 보냅니다(held 처리는 keyboard_report 와 같다).
    auto mouse_report = [&](std::uint8_t buttons) {
        Mouse bytes = mouse;
        bytes[0] = buttons;
        mouse_held |= buttons != 0;
        report("absolute mouse", buttons != 0, [&] { return transport_.mouse(bytes); });
        mouse_held = buttons != 0;
    };
    // release 는 유지 상태를 비우고, 눌렸을 수 있는 채널에만 빈 보고서를 보냅니다.
    // 해제 실패는 예외로 멈추지 않고 release_errors 에 모아, 키보드 해제가 실패해도 마우스 해제는 시도하게 한다.
    // (앱으로서 설명) release 는 '어떤 경우에도 키를 뗀다' 원칙의 실행자다. 시퀀스 끝·예외 뒤·명시적 Release 단계에서 불린다.
    auto release = [&] {
        modifiers = 0;
        held_keys.clear();
        mouse[0] = 0;
        if (keyboard_held) {
            try {
                keyboard_report();
            } catch (const std::exception& error) {
                result.release_errors.push_back(error.what());
            }
        }
        if (mouse_held) {
            try {
                mouse_report(0);
            } catch (const std::exception& error) {
                result.release_errors.push_back(error.what());
            }
        }
    };
    // key 는 combo 를 kKeyHoldMs 동안 눌렀다 떼고 kReleaseGapMs 를 쉽니다(keyboard 단계와 글자 한 타건).
    auto key = [&](const common::KeyCombo& combo) {
        keyboard_report(combo);
        wait(kKeyHoldMs);
        keyboard_report();
        wait(kReleaseGapMs);
    };
    // timed_wait 는 wait 단계·글자 사이 간격을 지터를 더해 기다리고 waits 에 기록합니다.
    // actual_ms 는 요청한 대기, measured_ms 는 실제로 잰 대기다. char 는 keyboard_string 의 글자 인덱스(없으면 null).
    auto timed_wait = [&](int base, Json character = nullptr) {  // (언어/문법 설명) Json character = nullptr: 기본값이 JSON null. 글자 인덱스가 없을 때 null 로 기록된다.
        const auto factor = job.jitter ? jitter_factor(random) : 0.0;
        const auto requested = base * (1.0 + factor / 10.0);  // (앱으로서 설명) 지터는 대기를 늘리기만 한다(+1~10%). 사람 입력처럼 매번 조금씩 다른 간격을 만든다.
        const auto before = Clock::now();
        wait(requested);
        waits.push_back({{"step", completed}, {"char", character}, {"base_ms", base},
                         {"random_factor", factor}, {"actual_ms", requested},
                         {"measured_ms", elapsed_ms(before)}});
    };
    // confirm_cursor 는 마지막 goto 위치를 CursorCheckRequest 로 묻고 답을 kCursorTimeout 까지 기다립니다.
    // BLE 절대좌표가 Windows 커서에 실제로 반영됐는지 화면으로 확인한 뒤에만 클릭·키를 보내려는 것입니다.
    // 확인되면 kCursorSettleMs 를 더 기다리고, 미확인·시간 초과면 CursorUnconfirmed, 취소면 Cancelled 를 던진다.
    /*
     * (앱으로서 설명) 커서 확인 왕복: 실행 스레드 → (콜백) CursorCheckRequest publish → 엔진 → 화면 adapter 가 노트북 송신기에 'X' 질의
     *   → 응답 좌표가 ±3px 이내면 confirmed → CursorCheckResult → 엔진 → HidAdapter::on_cursor_result → cursor_result() → wake_.
     *   1.2초 안에 확인되지 않으면 클릭하지 않고 cursor_unconfirmed 로 끝낸다. 사냥(Hunter)은 이 결과면 그 대상만 건너뛰고 1초 뒤 다시 고른다.
     * (개발지식을 위한 설명) 요청을 보내기 '전에' cursor_check_ 를 등록해야 한다. 답이 아주 빨리 와도 cursor_result 가 짝을 찾을 수 있게(경쟁 조건 방지).
     *   (id, step) 짝 맞추기는 늦게 도착한 이전 질의의 답이 새 질의를 통과시키는 것을 막는다.
     * (언어/문법 설명) const auto [x, y] = *unconfirmed_cursor; 는 구조적 바인딩(C++17): pair 의 first/second 를 이름 붙여 꺼낸다.
     */
    auto confirm_cursor = [&](int x, int y) {
        const auto deadline = Clock::now() + kCursorTimeout;
        {
            std::lock_guard lock(mutex_);
            if (cancelled_) throw Cancelled();
            // 요청을 내기 전에 등록해야 답이 먼저 도착해도 버려지지 않는다.
            cursor_check_ = CursorCheck{job.id, completed, std::nullopt, {}};  // (언어/문법 설명) std::nullopt: 비어 있는 optional 값.
        }
        if (on_cursor_check_) {
            const double deadline_mono = std::chrono::duration<double>(deadline.time_since_epoch()).count();  // (언어/문법 설명) 단조 시계 기준 마감 시각을 초(double)로 바꿔 메시지에 싣는다(화면 adapter 도 같은 steady 시계를 쓴다).
            on_cursor_check_(msg::CursorCheckRequest{job.id, completed, msg::PointI{x, y}, deadline_mono});
        }
        {
            std::unique_lock lock(mutex_);
            wake_.wait_until(lock, deadline, [&] { return cancelled_ || cursor_check_->confirmed.has_value(); });
            const bool confirmed = cursor_check_->confirmed.value_or(false);  // (언어/문법 설명) value_or(false): 값이 없으면(시간 초과) false.
            const auto detail = cursor_check_->confirmed ? cursor_check_->detail : "cursor check timed out";
            // 락 안에서 지워 이후 늦게 온 답이 cursor_result 에서 버려지게 한다.
            cursor_check_.reset();
            if (cancelled_) throw Cancelled();
            if (!confirmed)
                throw CursorUnconfirmed("desktop cursor not confirmed at (" + std::to_string(x) + "," +
                                        std::to_string(y) + ") · " + detail);
        }
        unconfirmed_cursor.reset();
        wait(kCursorSettleMs);
    };

    using common::StepKind;  // (언어/문법 설명) using 선언: 이 함수 안에서 common::StepKind 를 StepKind 로 짧게 쓴다.
    try {
        for (const auto& step : job.steps) {  // (언어/문법 설명) 범위 기반 for + const auto&: 각 단계를 복사 없이 읽기 전용으로 순회.
            // 단계마다 취소 검사 지점이다.
            wait(0);
            // 실행 중에는 failed_step 이 "지금 단계"를 가리키므로, 예외로 빠지면 그대로 실패 단계가 된다.
            result.failed_step = completed;
            const auto before = elapsed_ms(started);
            // 노트북에 실제 입력(누름)을 일으키는 명령이다. 해제 계열(mouseup·keyup·release)과 이동·대기는
            // 커서 위치와 무관하거나 해롭지 않으므로 확인을 요구하지 않는다.
            const bool triggers_input = step.kind == StepKind::Click || step.kind == StepKind::MouseDown ||
                                        step.kind == StepKind::Keyboard || step.kind == StepKind::KeyDown ||
                                        step.kind == StepKind::KeyboardString;
            const bool cursor_required = unconfirmed_cursor.has_value() && triggers_input;
            if (cursor_required) confirm_cursor(unconfirmed_cursor->first, unconfirmed_cursor->second);
            const auto action_started = elapsed_ms(started);
            // (언어/문법 설명) enum class 에 대한 switch. 모든 열거값을 다루므로 -Wswitch 경고가 없고, 새 StepKind 를 더하면 컴파일러가 누락을 알려 준다.
            switch (step.kind) {
            case StepKind::Goto: {  // (언어/문법 설명) case 안에서 지역 변수를 선언하려면 { } 블록이 필요하다(점프가 초기화를 건너뛰지 않게).
                // 데스크톱 픽셀을 HID 절대좌표 0..32767 로 비례 변환해 little-endian uint16 으로 [1..2]=X, [3..4]=Y 에 넣는다.
                // (개발지식을 위한 설명) absolute_axis = 짝수 반올림(픽셀 × 32767 / (크기 − 1)). 1920 폭이면 x=1919 가 32767(오른쪽 끝)이 된다.
                const unsigned x = common::absolute_axis(step.x, common::kDesktopWidth);
                const unsigned y = common::absolute_axis(step.y, common::kDesktopHeight);
                mouse[1] = x & 255;  // (언어/문법 설명) & 255 는 낮은 8비트, >> 8 은 높은 8비트. little-endian 으로 나눠 담는다.
                mouse[2] = x >> 8;
                mouse[3] = y & 255;
                mouse[4] = y >> 8;
                // 누른 채인 버튼을 유지하며 이동한다(드래그).
                mouse_report(mouse[0]);
                if (job.verify_cursor) unconfirmed_cursor.emplace(step.x, step.y);
                break;
            }
            case StepKind::Wait: timed_wait(step.wait_ms); break;
            case StepKind::Click:
                mouse_report(mouse[0] | step.button_bits);
                wait(kMouseHoldMs);
                mouse_report(mouse[0]);
                wait(kReleaseGapMs);
                break;
            case StepKind::Keyboard: key(step.combo); break;
            case StepKind::KeyboardString:
                // 유지 중인 키가 있으면 글자 입력이 단축키로 바뀌므로 거부한다.
                // (앱으로서 설명) 예: Shift 를 keydown 으로 누른 채 문자열을 치면 대문자·단축키로 바뀌어 의도와 다른 입력이 된다.
                if (modifiers || !held_keys.empty()) throw std::invalid_argument("keyboard_string while keys held");
                for (std::size_t index = 0; index < step.text.size(); ++index) {
                    for (const auto& stroke : step.text[index]) key(stroke);
                    // 글자 사이에만 간격을 둔다. 마지막 글자 뒤 간격은 다음 wait 단계가 맡는다.
                    if (index + 1 < step.text.size()) timed_wait(step.interval_ms, index);
                }
                break;
            case StepKind::KeyDown:
                modifiers |= step.combo.modifiers;
                for (auto usage : step.combo.keys)
                    if (std::find(held_keys.begin(), held_keys.end(), usage) == held_keys.end())
                        held_keys.push_back(usage);
                keyboard_report();
                break;
            case StepKind::KeyUp:
                modifiers &= ~step.combo.modifiers;  // (언어/문법 설명) &= ~bits: 해당 비트만 끈다(비트 반전 후 AND).
                for (auto usage : step.combo.keys)
                    held_keys.erase(std::remove(held_keys.begin(), held_keys.end(), usage), held_keys.end());  // (언어/문법 설명) erase-remove 관용구: remove 가 지울 값을 뒤로 몰고 새 끝을 돌려주면 erase 가 그 뒤를 잘라 낸다.
                keyboard_report();
                break;
            case StepKind::MouseDown:
                mouse[0] |= step.button_bits;
                mouse_report(mouse[0]);
                break;
            case StepKind::MouseUp:
                mouse[0] &= ~step.button_bits;
                mouse_report(mouse[0]);
                break;
            case StepKind::Release:
                release();
                // 명시적 release 단계의 해제 실패는 그 단계의 실패로 본다.
                if (!result.release_errors.empty()) throw std::runtime_error("HID release failed");
                break;
            }
            timings.push_back({{"step", completed}, {"command", step.name}, {"start_ms", before},
                               {"end_ms", elapsed_ms(started)}});
            if (cursor_required) timings.back()["cursor_confirm_and_settle_ms"] = action_started - before;
            ++completed;
        }
        if (job.confirm_final_goto) {
            const auto last_move = std::find_if(job.steps.rbegin(), job.steps.rend(),
                [](const auto& step) { return step.kind == StepKind::Goto; });
            if (last_move == job.steps.rend())
                throw CursorUnconfirmed("photo sequence has no goto to confirm");
            confirm_cursor(last_move->x, last_move->y);
        }
        result.failed_step.reset();
    // (언어/문법 설명) catch 는 위에서부터 첫 번째로 맞는 것이 선택된다. 구체적인 예외 타입을 먼저 둔다.
    } catch (const Cancelled& error) {
        result.status = msg::SequenceStatus::Cancelled;
        result.error = error.what();
    } catch (const CursorUnconfirmed& error) {
        result.status = msg::SequenceStatus::CursorUnconfirmed;
        result.error = error.what();
    } catch (const std::exception& error) {
        result.status = msg::SequenceStatus::Failed;
        result.error = error.what();
    }
    // 어떤 경로로 끝났든 남은 입력을 해제한다. 정상 종료라면 held 가 모두 false 라 보고서를 보내지 않는다.
    // (앱으로서 설명) '어떤 경로로 끝나도 키를 뗀다' 를 보장하는 한 줄. 이 앱 HID 설계의 가장 중요한 안전 장치다.
    release();
    // cancelled 는 해제 실패가 있어도 cancelled 로 둔다(옛 C++ 와 같다). failed 는 원래 오류를 유지한다.
    if (!result.release_errors.empty() && (result.status == msg::SequenceStatus::Completed ||
                                           result.status == msg::SequenceStatus::CursorUnconfirmed)) {
        result.status = msg::SequenceStatus::Failed;
        result.error = "HID release failed";
    }
    result.steps_completed = completed;
    result.elapsed_ms = elapsed_ms(started);
    // 단조 시계 기준 완료 시각(초)이다. 판단 계층이 다음 결정의 기준 시각으로 쓴다.
    result.completed_mono = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();  // (언어/문법 설명) steady_clock 의 epoch 는 정해져 있지 않지만(보통 부팅 시각) 같은 프로세스 안에서 비교하는 용도로는 충분하다.
    result.step_timings = std::move(timings);
    result.waits = std::move(waits);
    {
        // 결과를 내기 전에 active_ 를 내려, 결과를 받자마자 보낸 다음 제출이 busy 가 되지 않게 한다.
        std::lock_guard lock(mutex_);
        active_ = false;
    }
    if (on_finished_) on_finished_(msg::SequenceFinished{job.id, job.owner, std::move(result)});  // (앱으로서 설명) on_finished_ 는 HidAdapter 가 넣은 bus.publish 람다. 실행 스레드에서 publish 해도 버스는 스레드 안전하다.
}

}  // namespace pi::adapters
