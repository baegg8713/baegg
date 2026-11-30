/*
 * [파일 개요] src/app/app.cpp — App(조립 지점·엔진 루프) 구현
 *
 * (앱으로서 설명)
 *   생성자: 부품을 만들고(각 부품 생성자가 bus.subscribe 로 구독 등록), start(): 시작 로그·설정 읽기 요청 후 엔진 스레드 시작,
 *   engine_loop(): 10ms Tick 을 publish 하고 그 사이 메시지를 dispatch, stop(): 스레드를 정해진 순서로 멈춘다.
 *   pi_app 실행 중 "게임 상태 판단 → 입력" 의 모든 계산이 engine_loop 가 도는 스레드 하나에서 일어난다.
 *
 * (개발지식을 위한 설명)
 *   - 이벤트 루프(event loop): "다음 일정(Tick)까지 잠들되, 이벤트가 오면 깨어 처리" 하는 구조. GUI·게임·서버에서 흔하다.
 *   - 고정 주기 타이머에서 "밀린 Tick 을 몰아 보내지 않기(catch-up 금지)": 처리가 늦어졌을 때 Tick 폭주로 더 밀리는 악순환을 막는다.
 *   - 최후의 예외 방어선(dispatch_safely): 한 handler 의 버그로 엔진 스레드가 죽으면 앱 전체가 멈추므로 로그만 남기고 계속한다.
 *   - 그레이스풀 셧다운(graceful shutdown): Shutdown 메시지 → 각 계층 정리 → 남은 메시지 처리 → 스레드 join → 로그 저장 마지막.
 *
 * (언어/문법 설명)
 *   멤버 초기화 목록(: bus_(bus), ...), std::make_unique, std::thread + 람다, std::chrono(steady_clock, system_clock, duration_cast, ceil),
 *   try/catch(...), std::filesystem, std::error_code(예외 대신 오류 코드를 받는 오버로드)가 쓰인다.
 */
#include "app/app.hpp"
#include "app/mobile_panel.hpp"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "adapters/capture/capture_adapter.hpp"
#include "adapters/hid/hid_adapter.hpp"
#include "adapters/screen/screen_adapter.hpp"
#include "adapters/storage/storage_adapter.hpp"
#include "decide/decision_engine.hpp"
#include "interpret/packet/packet_interpreter.hpp"
#include "interpret/vision/frame_interpreter.hpp"
#include "messages/storage.hpp"
#include "state/state_model.hpp"

namespace pi::app {

namespace {

// absolute_text 는 경로를 절대 경로 문자열로 바꿉니다(실패하면 그대로).
// Python 시작 로그가 resolve() 한 경로를 찍어, 어느 디렉터리를 쓰는지 로그만 보고 알 수 있었던 것과 같게 한다.
// (언어/문법 설명) std::error_code 를 넘기는 filesystem 함수는 실패 때 예외를 던지지 않고 error 에 오류를 담는다. if (error) 로 검사한다.
std::string absolute_text(const std::string& path) {
    std::error_code error;
    auto absolute = std::filesystem::weakly_canonical(std::filesystem::absolute(path, error), error);
    return error ? path : absolute.string();
}

// executable_text 는 지금 실행 파일의 경로입니다(/proc/self/exe, 읽지 못하면 "?").
// Python 시작 로그의 "실행 소스" 자리에 C++ 판은 실행 파일을 찍어, 어느 빌드가 도는지 구분하게 한다.
std::string executable_text() {
    std::error_code error;
    // (개발지식을 위한 설명) /proc/self/exe 는 리눅스가 제공하는 "지금 실행 중인 파일" 심볼릭 링크다.
    auto path = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::string("?") : path.string();
}

}  // namespace

/*
 * (앱으로서 설명)
 *   부품 생성 순서 = 구독 등록 순서 = 같은 메시지를 받을 때의 handler 호출 순서다. 예를 들어 Tick 은 StateModel 이 DecisionEngine 보다 먼저 받는다.
 *   SequenceBuilder 모드는 저장 adapter 만 만들고 일찍 return 한다(UI 의 시퀀스 편집기가 파일만 쓰면 되므로).
 * (언어/문법 설명)
 *   - : bus_(bus), options_(std::move(options)), mode_(mode) 는 "멤버 초기화 목록". 본문 실행 전에 멤버를 바로 초기화한다(참조 멤버는 반드시 여기서).
 *   - std::make_unique<T>(args...): new 없이 unique_ptr 을 만든다. 예외가 나도 메모리가 새지 않는다.
 *   - [this](const msg::Shutdown&) { ... } : 이름 없는 매개변수. 내용은 안 쓰고 "왔다" 는 사실만 쓴다.
 *   - shutdown_.store(true): atomic 에 값 쓰기. 다른 스레드(main 의 wait_shutdown 등)에서 load() 로 안전하게 읽는다.
 */
App::App(bus::Bus& bus, AppOptions options, AppMode mode) : bus_(bus), options_(std::move(options)), mode_(mode) {
    // 조립 지점이 받는 메시지는 Shutdown 하나다(엔진 루프를 끝낼 때를 안다). 같은 Shutdown 의 다른 handler 와 순서는 상관없다:
    // 루프는 dispatch 가 큐를 다 비운 뒤에 이 표시를 본다.
    bus_.subscribe<msg::Shutdown>([this](const msg::Shutdown&) { shutdown_.store(true); });
    if (options_.echo_logs) {
        bus_.subscribe<msg::LogLine>([](const msg::LogLine& line) {
            std::fprintf(stdout, "[%s] %s\n", line.source.empty() ? "-" : line.source.c_str(), line.text.c_str());
            std::fflush(stdout);
        });
    }

    // 생성 순서는 Python Application.__init__ 과 같다: 디렉터리·로그 파일 → 캡처 → (BLE) → 판단 → 화면 수신.
    // 해석·상태는 Python 에서 캡처·판단 안에 있던 부품이라 그 사이에 둔다. HID 는 Python 처럼 생성만으로는 BlueZ 를 켜지 않는다.
    storage_ = std::make_unique<adapters::StorageAdapter>(bus_, options_.storage);
    if (mode_ == AppMode::SequenceBuilder) return;
    capture_ = std::make_unique<adapters::CaptureAdapter>(bus_, options_.capture);
    packets_ = std::make_unique<interpret::PacketInterpreter>(bus_, options_.lookup_path);
    state_ = std::make_unique<state::StateModel>(bus_);
    frames_ = std::make_unique<interpret::FrameInterpreter>(bus_);
        // (언어/문법 설명) 삼항 연산자로 "주입된 난수가 있으면 그것, 없으면 메르센 트위스터 기본 난수" 를 고른다. 두 쪽 타입이 같아야 한다(shared_ptr<Random>).
    auto random = options_.random ? options_.random : std::make_shared<decide::MersenneRandom>();
    decide_ = std::make_unique<decide::DecisionEngine>(bus_, std::move(random));
    const auto config_path = std::filesystem::path(options_.root) / "reconnect.json";
    if (std::ifstream config{config_path}; config) {
        try {
            const auto settings = nlohmann::json::parse(config);
            auto sequence_loader = [&](const char* key, const char* fallback) {
                auto path = std::filesystem::absolute(config_path.parent_path() / settings.value(key, std::string(fallback))).lexically_normal();
                return [path] {
                    std::ifstream file(path);
                    if (!file) throw std::runtime_error("시퀀스 열기 실패 · " + path.string());
                    auto steps = nlohmann::json::parse(file);
                    if (!steps.is_array() || steps.empty()) throw std::runtime_error("시퀀스가 비어 있거나 배열이 아닙니다 · " + path.string());
                    return steps;
                };
            };
            auto script = std::filesystem::absolute(config_path.parent_path() / "../게임실행_스크립트.py").lexically_normal();
            decide_->configure_reconnect(settings.at("interval_seconds").get<double>(),
                sequence_loader("sequence_1", "../게임실행_시퀀스_1.json"),
                sequence_loader("sequence_2", "../게임실행_시퀀스_2.json"),
                settings.value("command", std::vector<std::string>{"/usr/bin/python3", script.string()}));
        } catch (const std::exception& e) { log(std::string("재접속 설정 오류 · ") + e.what()); }
    }
    screen_ = std::make_unique<adapters::ScreenAdapter>(bus_, options_.screen);
    hid_ = std::make_unique<adapters::HidAdapter>(bus_, options_.hid);
    try {
        mobile_ = MobilePanel::open(bus_, options_.root, options_.storage.config_dir);
    } catch (const std::exception& e) { log(std::string("휴대폰 패널 시작 실패 · ") + e.what()); }
}

// (언어/문법 설명) 소멸자에서 stop() 을 부른다. stop() 은 여러 번 불러도 안전(stopped_ 확인)하게 만들어져 있어 명시적 stop 뒤에도 문제없다(멱등성).
App::~App() { stop(); }

/*
 * (앱으로서 설명) main 이 UI 를 만든 다음에 부른다. ReloadConfigs 를 보내면 저장 adapter 가 mapping.json 등을 읽어 ConfigLoaded 로 돌려준다.
 * (언어/문법 설명) std::thread([this] { engine_loop(); }) : 새 OS 스레드에서 람다(=engine_loop 호출)를 실행한다.
 */
void App::start() {
    if (started_) return;
    started_ = true;
    if (mode_ == AppMode::Full) {
        bus_.publish(msg::HidControl{msg::HidControl::Action::Start});
        log(std::string("앱 v") + kAppVersion + " · 실행 파일 " + executable_text() + " · 몬스터 보정 단위: 화면 픽셀");
        log("앱 로그 저장 위치 · " + absolute_text(options_.storage.log_dir));
    }
    // 각 계층은 기본값으로 만들어졌다. 저장 adapter 가 설정 파일을 읽어 ConfigLoaded 로 초기값을 알린다(Python 은 생성자에서 직접 읽었다).
    bus_.publish(msg::ReloadConfigs{});
    engine_running_.store(true);
    engine_ = std::thread([this] { engine_loop(); });
}

/*
 * (개발지식을 위한 설명)
 *   steady_clock 은 단조 시계(뒤로 가지 않음, 간격 측정용), system_clock 은 달력 시계(epoch 기준, NTP 로 바뀔 수 있음).
 *   두 시계를 연달아 읽어 "같은 순간" 의 두 표현으로 묶는다.
 * (언어/문법 설명)
 *   - time_since_epoch(): 시계 기준점부터의 경과 시간(duration).
 *   - std::chrono::duration<double>(d).count(): 초 단위 실수로 변환. duration_cast<nanoseconds> 는 정수 나노초로 변환(버림).
 */
msg::Tick App::make_tick(std::uint64_t sequence) {
    const auto mono = std::chrono::steady_clock::now().time_since_epoch();
    const auto wall = std::chrono::system_clock::now().time_since_epoch();
    msg::Tick tick;
    tick.now_mono = std::chrono::duration<double>(mono).count();
    tick.now_wall = std::chrono::duration<double>(wall).count();
    tick.now_wall_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(wall).count();
    tick.sequence = sequence;
    return tick;
}

/*
 * (앱으로서 설명) 엔진 스레드 본체. Shutdown 이 처리될 때까지 반복한다.
 *   [Tick 시각이 됐다] → Tick publish, 다음 시각 예약 / [아직] → bus.wait 로 남은 시간만큼 자다가 메시지가 오면 깸 → 매번 dispatch.
 * (개발지식을 위한 설명)
 *   next += period 로 "절대 시각 기준" 예약을 해 주기 오차가 누적되지 않게 한다(드리프트 방지). 단 크게 밀리면 now 기준으로 다시 잡는다.
 * (언어/문법 설명)
 *   - using Clock = std::chrono::steady_clock; 함수 안 지역 타입 별칭.
 *   - std::chrono::ceil<milliseconds>(d): 올림 변환(C++17). 0.3ms 남았으면 1ms 로 올린다.
 *   - std::max(a, b): 두 값 중 큰 것(<algorithm>). 같은 타입이어야 한다.
 */
void App::engine_loop() {
    using Clock = std::chrono::steady_clock;
    const auto period = options_.tick_period;
    auto next = Clock::now();
    while (!shutdown_.load()) {
        const auto now = Clock::now();
        if (now >= next) {
            bus_.publish(make_tick(++tick_sequence_));
            next += period;
            // 처리가 밀려 여러 주기를 놓쳤으면 따라잡으려고 Tick 을 몰아 보내지 않는다(판단은 Tick 의 시각만 쓴다).
            if (next <= now) next = now + period;
        } else {
            // 다음 Tick 까지 잔다. 메시지가 오면(패킷·판독·명령) 바로 깨어 처리한다. 1ms 아래는 올려 바쁜 대기를 피한다.
            auto wait = std::chrono::ceil<std::chrono::milliseconds>(next - now);
            bus_.wait(std::max(wait, std::chrono::milliseconds(1)));
        }
        dispatch_safely();
    }
    // Shutdown 을 처리하며 계층이 보낸 메시지(CancelSequence·LogLine·TraceClose 등)를 이 스레드에서 마저 보낸다.
    dispatch_safely();
    engine_running_.store(false);
    {
        std::lock_guard lock(done_mutex_);
        engine_done_ = true;
    }
    done_wake_.notify_all();
}

// (언어/문법 설명) catch (const std::exception& e) 는 표준 예외를, catch (...) 는 그 밖의 모든 예외를 잡는다. what() 은 예외 메시지.
void App::dispatch_safely() {
    try {
        bus_.dispatch();
    } catch (const std::exception& error) {
        log(std::string("엔진 처리 오류 · ") + error.what());
    } catch (...) {
        log("엔진 처리 오류 · 알 수 없는 예외");
    }
}

// (앱으로서 설명) UI 없는 빌드에서 main 이 "Ctrl+C 로 Shutdown 이 처리될 때까지" 기다리는 데 쓴다. UI 빌드에서는 ui.run() 이 끝난 뒤 바로 돌아온다.
// (언어/문법 설명) condition_variable::wait(lock, 술어) 는 술어가 참이 될 때까지 무한정, wait_for 는 시간 제한까지 기다리고 술어 결과를 돌려준다.
bool App::wait_shutdown(std::optional<std::chrono::milliseconds> timeout) {
    std::unique_lock lock(done_mutex_);
    if (!started_) return false;
    if (!timeout) {
        done_wake_.wait(lock, [this] { return engine_done_; });
        return true;
    }
    return done_wake_.wait_for(lock, *timeout, [this] { return engine_done_; });
}

/*
 * (앱으로서 설명)
 *   종료 순서: 엔진 스레드 join → 캡처 중지 → HID 중지(실행 중 시퀀스 취소, 눌린 키 해제, BlueZ 해제까지 기다림) → 화면·판독 중지
 *   → 남은 메시지(로그 등) 처리 → 마지막으로 저장 adapter 중지(로그 파일을 다 쓰게).
 * (개발지식을 위한 설명)
 *   엔진 스레드가 끝난 뒤에는 이 함수의 스레드가 dispatch 를 대신 돌린다. adapter 를 멈추면서 나온 메시지도 처리되어 로그로 남는다.
 * (언어/문법 설명) thread::joinable(): 아직 join 하지 않은 실행 중(또는 끝났지만 회수 안 된) 스레드인지. join() 은 스레드가 끝날 때까지 기다린다.
 */
void App::stop() {
    if (stopped_) return;
    stopped_ = true;
    if (!shutdown_.load()) bus_.publish(msg::Shutdown{});
    if (engine_.joinable()) {
        engine_.join();
    } else {
        // 엔진 스레드를 띄우지 않았으면(시작 전 실패) 이 스레드가 Shutdown 을 처리한다.
        dispatch_safely();
    }
    // 여기부터 dispatch 하는 스레드는 이 스레드뿐이다(엔진 스레드는 끝났다).
    // 순서는 Python close 와 같다: 캡처 중지 → HID 종료(눌린 키·버튼 해제와 BlueZ 등록 해제를 기다린다) → 화면 수신 중지.
    if (capture_) capture_->stop();
    dispatch_safely();
    if (hid_) hid_->stop();
    dispatch_safely();
    if (screen_) screen_->stop();
    if (frames_) frames_->stop();
    // 멈추며 보낸 메시지(CaptureEnded·SequenceFinished(cancelled)·LogLine)를 처리해 로그 파일까지 넘긴 뒤 저장을 멈춘다.
    dispatch_safely();
    if (storage_) storage_->stop();
}

std::uint16_t App::screen_port() const { return screen_ ? screen_->bound_port() : 0; }

void App::log(const std::string& text) { bus_.publish(msg::LogLine{text, "app"}); }

}  // namespace pi::app
