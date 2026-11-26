// HID 시퀀스의 검증과 실행을 맡는 파일입니다(HID 계층).
// main.cpp 가 IPC 로 받은 steps 를 parse_steps 로 검증하고 HidWorker::submit 으로 넘기면, 이 파일의 전용 스레드가
// 지정 CPU 에 고정된 채 대기·키 누름·마우스 이동/클릭·해제 보고서를 Transport(bluez.cpp 또는 모의 전송)로 순서대로 보낸다.
// 실행이 끝나면(완료·취소·실패·커서 미확인) 눌린 키와 버튼을 모두 해제하고, 보고서·단계·대기 시간 기록을 담은 result 를 낸다.
// verify_cursor 가 켜져 있으면 goto 뒤 첫 입력 전에 cursor_check 를 내보내 Python(화면 판독)의 확인을 기다린다.
#include "hid_worker.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <random>
#include <stdexcept>
#include <system_error>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#elif defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#endif

namespace pi {
namespace {

// 누름·해제 사이의 고정 시간(밀리초)입니다.
// 너무 짧으면 Windows·게임이 누름을 놓치므로 keyboard 는 100ms, click 은 120ms 동안 누르고(DEVELOPMENT.md),
// 해제 뒤 release_gap_ms(35ms)를 두어 연속 입력이 하나로 합쳐지지 않게 한다.
// cursor_settle_ms(40ms)는 커서 위치가 확인된 뒤 클릭·키 입력 전에 두는 여유다.
constexpr int key_hold_ms = 100;
constexpr int mouse_hold_ms = 120;
constexpr int release_gap_ms = 35;
constexpr int cursor_settle_ms = 40;
// cursor_timeout 은 cursor_check 응답을 기다리는 최대 시간(1.2초)입니다.
// 화면 판독이 멈춰도 시퀀스가 무한정 서지 않게 하고, 넘으면 cursor_unconfirmed 로 끝낸다.
// Python 쪽 screen.py 의 확인 기한(.8초)보다 길게 잡혀 있어 그쪽 실패 응답이 먼저 오는 것으로 보인다.
constexpr auto cursor_timeout = std::chrono::milliseconds(1200);

// commands 는 IPC 단계 이름과 Command 의 대응표입니다.
// 이름은 hid_sequence.py 의 시퀀스 JSON 과 같아야 하며, 표에 없는 이름은 parse_steps 의 at() 이 out_of_range 로 거부한다.
const std::map<std::string, Command> commands{
    {"goto", Command::Go}, {"wait", Command::Wait}, {"click", Command::Click},
    {"keyboard", Command::Key}, {"keyboard_string", Command::Text},
    {"keydown", Command::Down}, {"keyup", Command::Up}, {"mousedown", Command::MouseDown},
    {"mouseup", Command::MouseUp}, {"release", Command::Release},
};

// Cancelled 는 cancel·소멸로 실행이 중단됐음을 알리는 예외입니다.
// 대기 지점 어디서든 즉시 빠져나와 execute 의 catch 에서 status=cancelled 로 구분해 기록하려고 존재합니다.
class Cancelled : public std::runtime_error {
public:
    Cancelled() : std::runtime_error("sequence cancelled") {}
};

// CursorUnconfirmed 는 goto 뒤 화면에서 커서 위치를 확인하지 못했음을 알리는 예외입니다.
// 엉뚱한 위치를 클릭하기 전에 멈추고, 일반 실패와 달리 status=cursor_unconfirmed 로 구분해 상위가 재시도를 판단하게 하려는 것입니다.
class CursorUnconfirmed : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// bounded 는 JSON 값이 [low, high] 범위의 정수인지 확인하고 int 로 돌려줍니다.
// 실수(1.5)나 범위 밖 값이 int 변환에서 조용히 잘리지 않게 하려고 double 로 먼저 비교합니다.
int bounded(const Json& value, int low, int high) {
    if (!value.is_number_integer() || value.get<double>() < low || value.get<double>() > high)
        throw std::invalid_argument("integer argument out of range");
    return value.get<int>();
}

// read_combo 는 [modifiers, [키...]] 형태의 JSON 을 Combo 로 바꿉니다.
// 부트 키보드 보고서에 들어갈 수 있는 값만 받으려는 것입니다: modifier 0..255, 키 최대 6개, 키 코드 1..101
// (Report Map 의 키 배열 Logical Maximum 0x65=101 과 같다. 0 은 "키 없음"이라 받지 않는다).
Combo read_combo(const Json& value) {
    Combo combo{static_cast<uint8_t>(bounded(value.at(0), 0, 255)), {}};
    const auto& keys = value.at(1);
    if (!keys.is_array() || keys.size() > 6)
        throw std::invalid_argument("invalid keyboard report");
    for (const auto& key : keys)
        combo.keys.push_back(static_cast<uint8_t>(bounded(key, 1, 101)));
    return combo;
}

// pin_thread 는 호출한 스레드를 논리 CPU 하나에 고정하고 그 번호를 돌려줍니다.
// 입력 타이밍이 Python 앱 스레드와 경합하지 않게 하려는 것입니다(Python 은 reserve_input_cpu 로 그 CPU 를 비운다).
// selected<0 이면 지금 허용된 CPU 중 번호가 가장 큰 것을 고른다. 고정 후 native_cpu 로 실제 위치를 다시 확인하고,
// 어느 단계든 실패하면 예외를 던져 HID 서비스 시작 자체를 실패시킨다(조용히 고정 없이 돌지 않게).
int pin_thread(int selected) {
#ifdef __linux__
    if (selected < 0) {
        cpu_set_t allowed;
        const int error = pthread_getaffinity_np(pthread_self(), sizeof allowed, &allowed);
        if (error) throw std::system_error(error, std::generic_category(), "read HID affinity");
        for (int cpu = CPU_SETSIZE - 1; cpu >= 0; --cpu) {
            if (CPU_ISSET(cpu, &allowed)) { selected = cpu; break; }
        }
    }
    if (selected < 0 || selected >= CPU_SETSIZE) throw std::invalid_argument("invalid HID CPU");
    cpu_set_t target;
    CPU_ZERO(&target);
    CPU_SET(selected, &target);
    // Linux 에서는 부모(Python)가 줄여 둔 affinity 밖의 CPU 로도 스레드 단위로 다시 넓힐 수 있다.
    // 그래서 Python 이 자신에게서 뺀 CPU 를 --cpu 로 넘겨도 여기서 고정된다(cgroup cpuset 이 막지 않는 한).
    const int error = pthread_setaffinity_np(pthread_self(), sizeof target, &target);
    if (error) throw std::system_error(error, std::generic_category(), "pin HID thread to CPU " + std::to_string(selected));
#elif defined(_WIN32)
    DWORD_PTR allowed = 0, system = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system))
        throw std::runtime_error("read HID affinity failed");
    // Windows 의 affinity 마스크는 DWORD_PTR 비트 수(64비트에서 64개)까지만 다룬다.
    constexpr int count = sizeof(DWORD_PTR) * 8;
    if (selected < 0) {
        for (int cpu = count - 1; cpu >= 0; --cpu) {
            if (allowed & (DWORD_PTR(1) << cpu)) { selected = cpu; break; }
        }
    }
    if (selected < 0 || selected >= count || !(allowed & (DWORD_PTR(1) << selected)) ||
        !SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << selected))
        throw std::runtime_error("pin HID thread failed");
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
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

} // namespace

// native_cpu 는 현재 스레드가 실행 중인 논리 CPU 번호를 돌려줍니다.
// 고정이 실제로 지켜지는지 보고서마다 기록하려는 것입니다. 지원하지 않는 OS 는 -1(pin_thread 검증이 실패한다).
int native_cpu() {
#ifdef __linux__
    return sched_getcpu();
#elif defined(_WIN32)
    return static_cast<int>(GetCurrentProcessorNumber());
#else
    return -1;
#endif
}

// parse_steps 는 [[이름, 값], ...] 형태의 시퀀스를 검증해 Step 목록으로 바꿉니다.
// 잘못된 시퀀스가 실행 중간에 실패해 키가 눌린 채 남거나 엉뚱한 곳을 누르는 일을 실행 전에 막으려고 존재합니다.
// 규칙: 길이 1..10000, wait 가 아닌 동작 두 개가 연달아 오면 거부(사이에 명시적 wait 필수),
// 마우스 버튼 입력은 앞선 goto 가 있어야 하고 버튼 값은 1·2·4 만(3 은 두 버튼 동시라 거부),
// wait 는 1ms..1시간, keyboard_string 은 글자 최대 2000개·글자당 타건 최대 5개. 좌표는 0..width-1, 0..height-1(데스크톱 픽셀).
std::vector<Step> parse_steps(const Json& source, int width, int height) {
    if (!source.is_array() || source.empty() || source.size() > 10000)
        throw std::invalid_argument("invalid sequence length");
    std::vector<Step> steps;
    bool seen_position = false;
    // 직전 단계가 wait 가 아닌 동작이었는지다. 동작 사이 간격을 시퀀스 작성자가 명시하게 강제한다.
    bool action = false;
    for (const auto& entry : source) {
        const auto name = entry.at(0).get<std::string>();
        const auto& value = entry.at(1);
        Step step{commands.at(name), name, 0, 0, {}, {}};
        if (step.command == Command::Wait) action = false;
        else if (action) throw std::invalid_argument("explicit wait required between HID actions");
        else action = true;
        switch (step.command) {
        case Command::Go:
            step.first = bounded(value.at(0), 0, width - 1);
            step.second = bounded(value.at(1), 0, height - 1);
            seen_position = true;
            break;
        case Command::Wait:
            // 3600000ms = 1시간이 상한이다.
            step.first = bounded(value, 1, 3600000);
            break;
        case Command::Click: case Command::MouseDown: case Command::MouseUp:
            // 값은 버튼 비트(1=왼쪽, 2=오른쪽, 4=가운데)이고, hid_sequence.py 가 사용자 번호를 비트로 바꿔 보낸다.
            // 절대좌표 보고서는 위치를 항상 함께 싣기 때문에 goto 없이 누르면 (0,0) 을 누르게 된다.
            step.first = bounded(value, 1, 4);
            if (!seen_position || step.first == 3) throw std::invalid_argument("invalid mouse button or missing goto");
            break;
        case Command::Key: case Command::Down: case Command::Up:
            step.combo = read_combo(value);
            break;
        case Command::Text:
            // value = [[글자별 타건 목록...], 글자 사이 간격 ms]. 한 글자가 여러 타건(한글 조합 등)일 수 있다.
            step.first = bounded(value.at(1), 1, 3600000);
            if (!value.at(0).is_array() || value.at(0).empty() || value.at(0).size() > 2000)
                throw std::invalid_argument("invalid keyboard string length");
            for (const auto& character : value.at(0)) {
                if (!character.is_array() || character.empty() || character.size() > 5)
                    throw std::invalid_argument("invalid character strokes");
                auto& strokes = step.text.emplace_back();
                for (const auto& stroke : character) strokes.push_back(read_combo(stroke));
            }
            break;
        case Command::Release:
            if (!value.is_null()) throw std::invalid_argument("release requires null");
            break;
        }
        steps.push_back(std::move(step));
    }
    return steps;
}

// HidWorker 는 실행 스레드를 띄우고 그 스레드가 CPU 고정을 마칠 때까지 기다립니다.
// 고정 실패를 생성자 예외로 돌려 main 이 ready 대신 error 로 답하게 하려는 것입니다.
// 실패하면 이미 끝난 스레드를 join 한 뒤 다시 던진다(joinable 스레드가 남아 terminate 되지 않게).
HidWorker::HidWorker(Transport& transport, Emit emit, int cpu, int width, int height)
    : transport_(transport), emit_(std::move(emit)), width_(width), height_(height) {
    std::promise<int> ready;
    auto result = ready.get_future();
    thread_ = std::thread(&HidWorker::run, this, cpu, std::move(ready));
    try { cpu_ = result.get(); }
    catch (...) { thread_.join(); throw; }
}

// ~HidWorker 는 실행 중인 시퀀스를 취소하고 실행 스레드가 끝날 때까지 기다립니다.
// 종료(shutdown·stdin 닫힘) 때 눌린 키·버튼이 남지 않게 execute 의 해제 단계를 거치게 하려는 것입니다.
// 취소된 시퀀스의 result 는 emit 으로 나가며, Replies 가 아직 살아 있으므로 stdout 에 쓰인다.
HidWorker::~HidWorker() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = cancelled_ = true;
    }
    wake_.notify_all();
    thread_.join();
}

// submit 은 시퀀스를 실행 스레드에 넘기거나, 이미 실행 중이면 즉시 busy 결과를 냅니다.
// 큐에 쌓지 않는 이유는 오래된 입력이 늦게 실행되어 현재 화면과 어긋나는 것을 막기 위해서입니다(한 번에 하나).
// main 스레드에서 불린다. 새 작업을 받을 때 이전 cancel 표시를 지운다.
void HidWorker::submit(int64_t id, std::vector<Step> steps, bool jitter, uint64_t seed, bool verify_cursor) {
    {
        std::lock_guard lock(mutex_);
        if (!active_) {
            pending_ = Job{id, std::move(steps), jitter, seed, verify_cursor, Clock::now()};
            active_ = true;
            cancelled_ = false;
            wake_.notify_one();
            return;
        }
    }
    // emit 은 락 밖에서 부른다. emit 이 Replies 락을 잡으므로 두 락을 겹쳐 쥐지 않게 한다.
    emit_({{"type", "result"}, {"id", id}, {"status", "busy"}, {"steps_total", steps.size()},
           {"error", "another sequence is running"}});
}

// cursor_result 는 Python 이 보낸 커서 확인 결과를 기다리는 확인 요청에 기록합니다.
// (id, step) 이 지금 기다리는 확인과 다르면 버려, 시간 초과로 지나간 이전 확인 응답이 다음 확인을 통과시키지 않게 합니다.
void HidWorker::cursor_result(int64_t id, size_t step, bool confirmed, std::string detail) {
    {
        std::lock_guard lock(mutex_);
        if (!cursor_check_ || cursor_check_->id != id || cursor_check_->step != step) return;
        cursor_check_->confirmed = confirmed;
        cursor_check_->detail = std::move(detail);
    }
    wake_.notify_all();
}

// cancel 은 실행 중인 시퀀스에 취소를 표시하고 대기 중인 실행 스레드를 깨웁니다.
// 보고서 전송 중이 아니라 다음 대기 지점에서 멈추게 해, 해제 처리를 execute 한 곳에서만 하려는 것입니다.
// 실행 중인 시퀀스가 없으면 표시만 남고 다음 submit 이 지운다.
void HidWorker::cancel() {
    {
        std::lock_guard lock(mutex_);
        cancelled_ = true;
    }
    wake_.notify_all();
}

// status 는 전송 상태에 고정된 CPU 번호(io_cpu)를 더해 돌려줍니다.
// 연결 탭이 BLE 구독 상태와 선택된 입력 CPU 를 함께 보여 주게 하려는 것입니다(DEVELOPMENT.md).
// main 스레드에서 불리며 cpu_ 는 생성 뒤 바뀌지 않으므로 락이 필요 없다.
Json HidWorker::status() {
    auto status = transport_.status();
    status["io_cpu"] = cpu_;
    return status;
}

// run 은 실행 스레드 본체로, CPU 고정 결과를 생성자에 알린 뒤 작업을 하나씩 받아 실행합니다.
// 고정을 이 스레드 안에서 해야 pthread_self 기준으로 실행 스레드만 고정되기 때문입니다.
// stopping_ 이 서고 남은 작업이 없으면 끝난다. 남은 작업이 있으면 실행하되 cancelled_ 가 이미 true 라 곧 취소·해제된다.
void HidWorker::run(int cpu, std::promise<int> ready) {
    try { ready.set_value(pin_thread(cpu)); }
    catch (...) { ready.set_exception(std::current_exception()); return; }
    for (;;) {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return stopping_ || pending_.has_value(); });
        if (!pending_) return;
        auto job = std::move(*pending_);
        pending_.reset();
        lock.unlock();
        execute(job);
    }
}

// wait 는 주어진 밀리초 동안 자되, 취소되면 즉시 Cancelled 를 던집니다.
// sleep 대신 조건 변수로 자는 이유는 cancel 이 긴 wait(최대 1시간) 중에도 바로 멈추게 하려는 것입니다.
// milliseconds<=0 이면 취소 여부만 확인하는 검사 지점으로 쓰인다(execute 의 단계 시작마다 wait(0)).
void HidWorker::wait(double milliseconds) {
    std::unique_lock lock(mutex_);
    if (cancelled_) throw Cancelled();
    if (milliseconds <= 0) return;
    auto deadline = Clock::now() + std::chrono::duration<double, std::milli>(milliseconds);
    if (wake_.wait_until(lock, deadline, [&] { return cancelled_; })) throw Cancelled();
}

// execute 는 시퀀스 하나를 실행하고, 끝나면 모든 입력을 해제한 뒤 결과를 한 번 emit 합니다.
// 어떤 경로로 끝나도(완료·취소·커서 미확인·전송 실패) 키·버튼이 눌린 채 남지 않게 하려는 것이 핵심 제약입니다.
// 결과 status: completed / cancelled / cursor_unconfirmed / failed. 해제 보고서가 실패하면 completed·cursor_unconfirmed 도
// failed 로 바뀐다. 기록: reports(보고서별 시간·수락·CPU), step_timings, waits(지터 포함 실제 대기), release_errors.
// 실행 스레드에서만 불린다.
void HidWorker::execute(const Job& job) {
    const auto started = Clock::now();
    // seed 는 Python 이 time.time_ns() 로 준다. 같은 seed 로 같은 지터를 재현할 수 있게 결과에 seed 를 남긴다.
    std::mt19937_64 random(job.seed);
    // 지터 계수 0.1~1.0 을 아래에서 /10 하므로, 대기는 기본값의 +1%~+10% 로 늘어난다(줄지는 않는다).
    std::uniform_real_distribution<double> jitter_factor(.1, 1.0);
    Json reports = Json::array(), timings = Json::array(), waits = Json::array(), release_errors = Json::array();
    Json result{{"type", "result"}, {"id", job.id}, {"status", "completed"},
                {"steps_total", job.steps.size()}, {"seed", job.jitter ? Json(job.seed) : Json(nullptr)},
                {"error", nullptr}, {"failed_step", nullptr}, {"io_cpu", native_cpu()},
                {"queue_ms", elapsed_ms(job.queued)}};
    // 상대(노트북)가 지금 눌려 있다고 알고 있을 수 있는지다. 해제 보고서를 보낼지 판단하는 데 쓴다.
    bool keyboard_held = false, mouse_held = false;
    // keydown 으로 누른 채 유지 중인 modifier 와 키다. keyboard·keyboard_string 의 일시 입력은 여기에 더하지 않는다.
    uint8_t modifiers = 0;
    std::vector<uint8_t> held_keys;
    // 마지막 절대좌표 보고서다. [0]=누른 채인 버튼 비트, [1..4]=현재 위치. 버튼 보고서는 이 위치를 그대로 싣는다.
    Mouse mouse{};
    // verify_cursor 일 때 goto 뒤 아직 화면으로 확인하지 못한 위치(데스크톱 픽셀)다.
    std::optional<std::pair<int, int>> unconfirmed_cursor;
    size_t completed = 0;

    // report 는 보고서 하나를 보내고 시간·수락 여부·CPU 를 기록하며, 수락되지 않으면 예외로 실행을 멈춘다.
    // step 은 실행 중인 단계 번호(failed_step 값)이고, 시퀀스가 끝난 뒤의 마지막 해제에서는 null 이 된다.
    // accepted 는 로컬 D-Bus 가 신호를 받았다는 뜻이지 노트북이 입력을 받았다는 확인이 아니다(DEVELOPMENT.md).
    auto report = [&](const char* channel, bool pressed, auto send) {
        const auto start = elapsed_ms(started);
        const bool accepted = send();
        reports.push_back({{"step", result["failed_step"]}, {"channel", channel}, {"pressed", pressed},
                           {"start_ms", start}, {"end_ms", elapsed_ms(started)}, {"accepted", accepted},
                           {"cpu", native_cpu()}});
        if (!accepted) throw std::runtime_error(std::string(channel) + " HID report not accepted by transport");
    };
    // keyboard_report 는 유지 중인 키·modifier 에 extra 를 더한 키보드 보고서를 만들어 보냅니다.
    // 6키 롤오버 보고서라 합쳐서 7개 이상이면 보낼 수 없으므로 거부한다.
    auto keyboard_report = [&](const Combo& extra = {}) {
        Keyboard bytes{};
        bytes[0] = modifiers | extra.modifiers;
        auto keys = held_keys;
        for (auto key : extra.keys)
            if (std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
        if (keys.size() > 6) throw std::invalid_argument("too many held keys");
        // bytes[1] 은 예약 바이트라 0 으로 두고 키는 [2] 부터 채운다.
        std::copy(keys.begin(), keys.end(), bytes.begin() + 2);
        const bool pressed = bytes[0] || !keys.empty();
        // 보내기 전에 먼저 held 로 표시한다. 전송이 실패해도 상대가 눌림을 받았을 수 있으므로 해제를 시도하게 한다.
        // 전송이 성공했을 때만 아래에서 실제 상태로 맞춘다.
        keyboard_held |= pressed;
        report("keyboard", pressed, [&] { return transport_.keyboard(bytes); });
        keyboard_held = pressed;
    };
    // mouse_report 는 현재 위치에 주어진 버튼 비트를 실은 절대좌표 보고서를 보냅니다(held 처리는 keyboard_report 와 같다).
    auto mouse_report = [&](uint8_t buttons) {
        Mouse bytes = mouse;
        bytes[0] = buttons;
        mouse_held |= buttons != 0;
        report("absolute mouse", buttons != 0, [&] { return transport_.mouse(bytes); });
        mouse_held = buttons != 0;
    };
    // release 는 유지 상태를 비우고, 눌렸을 수 있는 채널에만 빈 보고서를 보냅니다.
    // 해제 실패는 예외로 멈추지 않고 release_errors 에 모아, 키보드 해제가 실패해도 마우스 해제는 시도하게 한다.
    auto release = [&] {
        modifiers = 0;
        held_keys.clear();
        mouse[0] = 0;
        if (keyboard_held) try { keyboard_report(); }
            catch (const std::exception& error) { release_errors.push_back(error.what()); }
        if (mouse_held) try { mouse_report(0); }
            catch (const std::exception& error) { release_errors.push_back(error.what()); }
    };
    // key 는 combo 를 key_hold_ms 동안 눌렀다 떼고 release_gap_ms 를 쉽니다(keyboard 단계와 글자 한 타건).
    auto key = [&](const Combo& combo) {
        keyboard_report(combo);
        wait(key_hold_ms);
        keyboard_report();
        wait(release_gap_ms);
    };
    // timed_wait 는 wait 단계·글자 사이 간격을 지터를 더해 기다리고 waits 에 기록합니다.
    // actual_ms 는 요청한 대기, measured_ms 는 실제로 잰 대기다. character 는 keyboard_string 의 글자 인덱스(없으면 null).
    auto timed_wait = [&](int base, Json character = nullptr) {
        const auto factor = job.jitter ? jitter_factor(random) : 0.0;
        const auto requested = base * (1.0 + factor / 10.0);
        const auto before = Clock::now();
        wait(requested);
        waits.push_back({{"step", completed}, {"char", character}, {"base_ms", base},
                         {"random_factor", factor}, {"actual_ms", requested},
                         {"measured_ms", elapsed_ms(before)}});
    };
    // confirm_cursor 는 마지막 goto 위치를 Python 에 cursor_check 로 묻고 답을 cursor_timeout 까지 기다립니다.
    // BLE 절대좌표가 Windows 커서에 실제로 반영됐는지 화면으로 확인한 뒤에만 클릭·키를 보내려는 것입니다.
    // 확인되면 cursor_settle_ms 를 더 기다리고, 미확인·시간 초과면 CursorUnconfirmed, 취소면 Cancelled 를 던진다.
    auto confirm_cursor = [&] {
        const auto [x, y] = *unconfirmed_cursor;
        const auto deadline = Clock::now() + cursor_timeout;
        {
            std::lock_guard lock(mutex_);
            if (cancelled_) throw Cancelled();
            // emit 전에 확인 요청을 등록해야 응답이 먼저 도착해도 버려지지 않는다.
            cursor_check_ = CursorCheck{job.id, completed, std::nullopt, {}};
        }
        emit_({{"type", "cursor_check"}, {"id", job.id}, {"step", completed}, {"x", x}, {"y", y}});
        {
            std::unique_lock lock(mutex_);
            wake_.wait_until(lock, deadline, [&] { return cancelled_ || cursor_check_->confirmed.has_value(); });
            const bool confirmed = cursor_check_->confirmed.value_or(false);
            const auto detail = cursor_check_->confirmed ? cursor_check_->detail : "cursor check timed out";
            // 락 안에서 지워 이후 늦게 온 응답이 cursor_result 에서 버려지게 한다.
            cursor_check_.reset();
            if (cancelled_) throw Cancelled();
            if (!confirmed) throw CursorUnconfirmed("desktop cursor not confirmed at (" +
                std::to_string(x) + "," + std::to_string(y) + ") · " + detail);
        }
        unconfirmed_cursor.reset();
        wait(cursor_settle_ms);
    };

    try {
        for (const auto& step : job.steps) {
            // 단계마다 취소 검사 지점이다.
            wait(0);
            // 실행 중에는 failed_step 이 "지금 단계"를 가리키므로, 예외로 빠지면 그대로 실패 단계가 된다.
            result["failed_step"] = completed;
            const auto before = elapsed_ms(started);
            const auto command = step.command;
            // 노트북에 실제 입력(누름)을 일으키는 명령이다. 해제 계열(mouseup·keyup·release)과 이동·대기는
            // 커서 위치와 무관하거나 해롭지 않으므로 확인을 요구하지 않는다.
            const bool triggers_input = command == Command::Click || command == Command::MouseDown ||
                command == Command::Key || command == Command::Down || command == Command::Text;
            const bool cursor_required = unconfirmed_cursor.has_value() && triggers_input;
            if (cursor_required) confirm_cursor();
            const auto action_started = elapsed_ms(started);
            switch (step.command) {
            case Command::Go: {
                // 데스크톱 픽셀(0..width-1, 0..height-1)을 HID 절대좌표 0..32767 로 비례 변환한다.
                // 32767 은 Report Map 의 절대좌표 Logical Maximum(0x7fff)이며, 양 끝 픽셀이 범위 양 끝에 오게 width-1 로 나눈다.
                const auto x = static_cast<unsigned>(std::nearbyint(step.first * 32767.0 / (width_ - 1)));
                const auto y = static_cast<unsigned>(std::nearbyint(step.second * 32767.0 / (height_ - 1)));
                // little-endian uint16 으로 [1..2]=X, [3..4]=Y 에 넣는다.
                mouse[1] = x & 255; mouse[2] = x >> 8;
                mouse[3] = y & 255; mouse[4] = y >> 8;
                // 누른 채인 버튼을 유지하며 이동한다(드래그).
                mouse_report(mouse[0]);
                if (job.verify_cursor) unconfirmed_cursor.emplace(step.first, step.second);
                break;
            }
            case Command::Wait: timed_wait(step.first); break;
            case Command::Click:
                mouse_report(mouse[0] | step.first);
                wait(mouse_hold_ms);
                mouse_report(mouse[0]);
                wait(release_gap_ms);
                break;
            case Command::Key: key(step.combo); break;
            case Command::Text:
                // 유지 중인 키가 있으면 글자 입력이 단축키로 바뀌므로 거부한다.
                if (modifiers || !held_keys.empty()) throw std::invalid_argument("keyboard_string while keys held");
                for (size_t index = 0; index < step.text.size(); ++index) {
                    for (const auto& stroke : step.text[index]) key(stroke);
                    // 글자 사이에만 간격을 둔다. 마지막 글자 뒤 간격은 다음 wait 단계가 맡는다.
                    if (index + 1 < step.text.size()) timed_wait(step.first, index);
                }
                break;
            case Command::Down:
                modifiers |= step.combo.modifiers;
                for (auto usage : step.combo.keys)
                    if (std::find(held_keys.begin(), held_keys.end(), usage) == held_keys.end()) held_keys.push_back(usage);
                keyboard_report();
                break;
            case Command::Up:
                modifiers &= ~step.combo.modifiers;
                for (auto usage : step.combo.keys)
                    held_keys.erase(std::remove(held_keys.begin(), held_keys.end(), usage), held_keys.end());
                keyboard_report();
                break;
            case Command::MouseDown: mouse[0] |= step.first; mouse_report(mouse[0]); break;
            case Command::MouseUp: mouse[0] &= ~step.first; mouse_report(mouse[0]); break;
            case Command::Release:
                release();
                // 명시적 release 단계의 해제 실패는 그 단계의 실패로 본다.
                if (!release_errors.empty()) throw std::runtime_error("HID release failed");
                break;
            }
            timings.push_back({{"step", completed}, {"command", step.name},
                               {"start_ms", before}, {"end_ms", elapsed_ms(started)}});
            if (cursor_required) timings.back()["cursor_confirm_and_settle_ms"] = action_started - before;
            ++completed;
        }
        result["failed_step"] = nullptr;
    } catch (const Cancelled& error) {
        result["status"] = "cancelled";
        result["error"] = error.what();
    } catch (const CursorUnconfirmed& error) {
        result["status"] = "cursor_unconfirmed";
        result["error"] = error.what();
    } catch (const std::exception& error) {
        result["status"] = "failed";
        result["error"] = error.what();
    }
    // 어떤 경로로 끝났든 남은 입력을 해제한다. 정상 종료라면 held 가 모두 false 라 보고서를 보내지 않는다.
    release();
    // cancelled 는 해제 실패가 있어도 cancelled 로 둔다(취소가 더 중요한 사실로 보인다). failed 는 원래 오류를 유지한다.
    if (!release_errors.empty() && (result["status"] == "completed" || result["status"] == "cursor_unconfirmed")) {
        result["status"] = "failed";
        result["error"] = "HID release failed";
    }
    result["steps_completed"] = completed;
    result["elapsed_ms"] = elapsed_ms(started);
    // 단조 시계 기준 완료 시각(초)이다. Python 의 판단이 다음 결정의 기준 시각으로 우선 쓴다(DEVELOPMENT.md).
    result["completed_monotonic"] = std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
    result["reports"] = std::move(reports);
    result["step_timings"] = std::move(timings);
    result["waits"] = std::move(waits);
    result["release_errors"] = std::move(release_errors);
    {
        // 결과를 내기 전에 active_ 를 내려, Python 이 결과를 받자마자 보낸 다음 submit 이 busy 가 되지 않게 한다.
        std::lock_guard lock(mutex_);
        active_ = false;
    }
    emit_(std::move(result));
}

} // namespace pi
