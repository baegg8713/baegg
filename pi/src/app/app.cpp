#include "app/app.hpp"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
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
std::string absolute_text(const std::string& path) {
    std::error_code error;
    auto absolute = std::filesystem::weakly_canonical(std::filesystem::absolute(path, error), error);
    return error ? path : absolute.string();
}

// executable_text 는 지금 실행 파일의 경로입니다(/proc/self/exe, 읽지 못하면 "?").
// Python 시작 로그의 "실행 소스" 자리에 C++ 판은 실행 파일을 찍어, 어느 빌드가 도는지 구분하게 한다.
std::string executable_text() {
    std::error_code error;
    auto path = std::filesystem::read_symlink("/proc/self/exe", error);
    return error ? std::string("?") : path.string();
}

}  // namespace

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
    auto random = options_.random ? options_.random : std::make_shared<decide::MersenneRandom>();
    decide_ = std::make_unique<decide::DecisionEngine>(bus_, std::move(random));
    screen_ = std::make_unique<adapters::ScreenAdapter>(bus_, options_.screen);
    hid_ = std::make_unique<adapters::HidAdapter>(bus_, options_.hid);
}

App::~App() { stop(); }

void App::start() {
    if (started_) return;
    started_ = true;
    if (mode_ == AppMode::Full) {
        log(std::string("앱 v") + kAppVersion + " · 실행 파일 " + executable_text() + " · 몬스터 보정 단위: 화면 픽셀");
        log("앱 로그 저장 위치 · " + absolute_text(options_.storage.log_dir));
    }
    // 각 계층은 기본값으로 만들어졌다. 저장 adapter 가 설정 파일을 읽어 ConfigLoaded 로 초기값을 알린다(Python 은 생성자에서 직접 읽었다).
    bus_.publish(msg::ReloadConfigs{});
    engine_running_.store(true);
    engine_ = std::thread([this] { engine_loop(); });
}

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

void App::dispatch_safely() {
    try {
        bus_.dispatch();
    } catch (const std::exception& error) {
        log(std::string("엔진 처리 오류 · ") + error.what());
    } catch (...) {
        log("엔진 처리 오류 · 알 수 없는 예외");
    }
}

bool App::wait_shutdown(std::optional<std::chrono::milliseconds> timeout) {
    std::unique_lock lock(done_mutex_);
    if (!started_) return false;
    if (!timeout) {
        done_wake_.wait(lock, [this] { return engine_done_; });
        return true;
    }
    return done_wake_.wait_for(lock, *timeout, [this] { return engine_done_; });
}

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
