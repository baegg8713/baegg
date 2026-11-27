/*
 * [파일 개요] src/app/main.cpp — pi_app 실행 파일의 진입점(main)
 *
 * (앱으로서 설명)
 *   `sh start_pi.sh` 가 빌드한 build/pi_app 을 실행하면 여기서 시작한다. 하는 일:
 *     1) 명령행 인자 확인(--sequence-builder 면 시퀀스 편집기만)
 *     2) HID 전용 CPU 예약(reserve_input_cpu) — 블루투스 입력 스레드가 다른 일에 방해받지 않게 CPU 하나를 비워 둔다
 *     3) 설정(AppOptions) 읽기 → Bus 생성 → 시그널 감시(SignalWatcher) → App 조립 → UI 조립
 *     4) app.start() 로 엔진 시작 → ui.run() 으로 화면 루프(메인 스레드) → 창이 닫히면 정리(최대 30초).
 *
 * (개발지식을 위한 설명)
 *   - 유닉스 시그널(SIGINT=Ctrl+C, SIGTERM=kill) 처리의 정석 "self-pipe trick": 시그널 handler 안에서는 락·malloc·로그 같은
 *     대부분의 함수를 쓰면 안 되고(async-signal-safe 한 write 정도만 허용), 그래서 파이프에 1바이트만 쓰고
 *     별도 스레드가 그 파이프를 읽어 정상 코드(버스 publish)로 처리한다.
 *   - CPU affinity 는 새 스레드가 부모에게서 물려받으므로, 스레드를 만들기 전에 정해야 한다.
 *   - 워치독(watchdog) 스레드: 정리가 30초 안에 안 끝나면 _Exit 로 강제 종료해 프로세스가 영원히 매달리지 않게 한다.
 *
 * (언어/문법 설명)
 *   - #ifdef PI_WITH_UI: CMake 가 UI 빌드일 때만 -DPI_WITH_UI=1 을 넘긴다. 조건부 컴파일로 UI 코드를 넣거나 뺀다.
 *   - POSIX C API(<unistd.h> 의 pipe2/read/write, <poll.h>, <signal.h> 의 sigaction)를 C++ 에서 직접 부른다. ::write 의 :: 는 전역 이름공간 함수라는 뜻.
 *   - [[maybe_unused]] 속성, 익명 네임스페이스, 블록 범위로 객체 수명(RAII) 제어가 쓰인다.
 */
// pi_app 진입점입니다(Python run_pi_app.py·start_pi.sh·sequence_builder.py 대신).
// 순서: HID CPU 예약 → 설정 → 시그널 handler → App 조립 → (UI 조립) → 엔진 시작 → UI 루프 또는 Shutdown 대기 → 종료.
// 앱이 만드는 스레드보다 먼저 CPU affinity 를 정해야 이후 스레드가 물려받는다(main 전에 라이브러리가 만든 스레드는 예외, 보고서 참고).
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <cerrno>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#include "adapters/hid/hid_adapter.hpp"
#include "app/app.hpp"
#include "app/app_options.hpp"
#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/storage.hpp"

#ifdef PI_WITH_UI
#include "ui/application.hpp"
#endif

namespace {

// (언어/문법 설명) constexpr std::chrono::seconds kCloseTimeout{30}; 컴파일 시간 상수인 30초.
// kCloseTimeout 은 종료 정리(HID 키 해제·BlueZ 해제·스레드 join)를 기다리는 최대 시간입니다.
// Python close 는 HID 가 응답하지 않아도 30초 뒤 강제로 창을 닫았다. 같은 시간이 지나면 프로세스를 끝낸다.
constexpr std::chrono::seconds kCloseTimeout{30};

// (언어/문법 설명) int g_signal_pipe[2]: C 배열. pipe2 가 [0] 에 읽기 끝, [1] 에 쓰기 끝 파일 디스크립터를 채운다. g_ 는 전역 변수 표시 관례.
// g_signal_pipe 는 시그널 handler 가 받은 시그널 번호를 SignalWatcher 스레드로 넘기는 파이프입니다([0]=읽기, [1]=쓰기).
// handler 안에서는 락·버스를 쓸 수 없고 write 만 안전하므로(async-signal-safe), 번호 한 바이트만 써서 넘긴다.
int g_signal_pipe[2] = {-1, -1};

/*
 * (개발지식을 위한 설명) errno 를 저장했다 되돌리는 이유: handler 가 끼어든 지점의 코드가 errno 를 검사 중일 수 있어, write 가 바꾼 errno 로 오판하지 않게 한다.
 * (언어/문법 설명) [[maybe_unused]] auto ignored = ::write(...); write 의 반환값(쓴 바이트 수)을 안 쓴다는 것을 표시해 "무시된 반환값" 경고를 막는다.
 */
// on_signal 은 SIGINT·SIGTERM handler 입니다: 시그널 번호를 파이프에 한 바이트로 씁니다.
// 시그널 마스크만으로는 막을 수 없었다: OpenCV 가 링크한 OpenBLAS 가 main 전에(정적 초기화) 스레드를 만들어
// 그 스레드들은 마스크를 물려받지 않고, 커널이 그쪽으로 시그널을 보내면 기본 동작(즉시 종료)으로 HID 키 해제를 건너뛰었다.
void on_signal(int signo) {
    const int saved = errno;
    const unsigned char byte = static_cast<unsigned char>(signo);
    [[maybe_unused]] auto ignored = ::write(g_signal_pipe[1], &byte, 1);
    errno = saved;
}

/*
 * (앱으로서 설명) Ctrl+C(SIGINT)나 systemd/kill(SIGTERM)을 받으면 "시그널 SIGINT · 종료 중…" 로그와 Shutdown 메시지를 버스에 보낸다.
 *   그러면 UI 루프와 엔진 루프가 정상 경로로 끝나 HID 키 해제가 보장된다.
 * (언어/문법 설명)
 *   - struct sigaction action {}; 값 초기화로 모든 필드를 0 으로 만든 뒤 handler 를 넣는다. SA_RESTART 는 시그널로 끊긴 시스템 호출을 자동 재시작.
 *   - pipe2(fds, O_CLOEXEC | O_NONBLOCK): 자식 프로세스에 물려주지 않고(CLOEXEC), 읽을 게 없으면 막히지 않는(NONBLOCK) 파이프.
 *   - for (;;) 는 무한 루프. poll 로 파이프에 읽을 데이터가 생길 때까지 잠든다(타임아웃 -1 = 무한).
 */
// SignalWatcher 는 SIGINT·SIGTERM 을 받아 msg::Shutdown 으로 바꾸는 스레드입니다.
// 시그널 handler 는 아무 스레드에서나 불리므로 파이프에 번호만 쓰고, 버스에 보내는 일은 이 스레드가 한다.
class SignalWatcher {
public:
    // SignalWatcher 는 파이프와 handler 를 설치하고 대기 스레드를 띄웁니다.
    // Shutdown 은 한 번만 보낸다(두 번째 Ctrl-C 로 정리가 겹치지 않게). 그 뒤 시그널은 정리가 끝날 때까지 삼킨다.
    explicit SignalWatcher(pi::bus::Bus& bus) : bus_(bus) {
        if (::pipe2(g_signal_pipe, O_CLOEXEC | O_NONBLOCK) != 0) throw std::runtime_error("signal pipe failed");
        struct sigaction action {};
        action.sa_handler = on_signal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART;
        sigaction(SIGINT, &action, nullptr);
        sigaction(SIGTERM, &action, nullptr);
        thread_ = std::thread([this] { run(); });
    }
    ~SignalWatcher() { stop(); }

    // stop 은 대기 스레드를 0 바이트로 깨워 끝내고 join 합니다. handler 는 그대로 둔다(이후 시그널은 파이프에 쌓이고 버려진다).
    // 종료 정리가 끝난 뒤 남은 스레드가 없게 한다.
    void stop() {
        if (!thread_.joinable()) return;
        const unsigned char quit = 0;
        [[maybe_unused]] auto ignored = ::write(g_signal_pipe[1], &quit, 1);
        thread_.join();
    }

private:
    // run 은 대기 스레드 본체입니다: 시그널 번호면 로그와 Shutdown 을 보내고, 0 이면 끝난다.
    // 파이프를 poll 로 기다려 바쁜 대기 없이 잔다.
    void run() {
        bool sent = false;
        for (;;) {
            pollfd p{g_signal_pipe[0], POLLIN, 0};
            if (::poll(&p, 1, -1) < 0) continue;
            unsigned char byte = 0;
            while (::read(g_signal_pipe[0], &byte, 1) == 1) {
                if (byte == 0) return;
                if (sent) continue;
                sent = true;
                bus_.publish(pi::msg::LogLine{std::string("시그널 ") + strsignal(byte) + " · 종료 중…", "app"});
                bus_.publish(pi::msg::Shutdown{});
            }
        }
    }

    pi::bus::Bus& bus_;
    std::thread thread_;
};

/*
 * (개발지식을 위한 설명) "시간 제한 있는 정리": 별도 스레드가 30초 타이머를 걸고, app.stop() 이 끝나면 done=true 로 알려 타이머를 해제한다.
 * (언어/문법 설명)
 *   - 람다 [&]: 지역 변수 mutex·wake·done 을 참조로 캡처. 람다 스레드가 끝나기 전에(watchdog.join) 지역 변수가 사라지지 않으므로 안전하다.
 *   - std::_Exit(1): 소멸자·atexit 처리 없이 즉시 프로세스를 끝낸다(이미 멈춘 정리를 기다리지 않으려고).
 */
// stop_with_deadline 은 app.stop() 을 부르고, kCloseTimeout 안에 끝나지 않으면 프로세스를 끝냅니다.
// BlueZ 해제가 D-Bus 에서 멈추는 경우에도 프로세스가 영원히 남지 않게 한다(Python finish_close 의 30초 타이머).
void stop_with_deadline(pi::app::App& app) {
    std::mutex mutex;
    std::condition_variable wake;
    bool done = false;
    std::thread watchdog([&] {
        std::unique_lock lock(mutex);
        if (!wake.wait_for(lock, kCloseTimeout, [&] { return done; })) {
            std::fprintf(stderr, "종료 정리가 %lld초 안에 끝나지 않아 강제로 끝냅니다.\n",
                         static_cast<long long>(kCloseTimeout.count()));
            std::_Exit(1);
        }
    });
    app.stop();
    {
        std::lock_guard lock(mutex);
        done = true;
    }
    wake.notify_all();
    watchdog.join();
}

// usage 는 명령행 도움말입니다.
// 환경 변수로만 받던 Python 판과 달리 실행 모드를 고르는 인자 하나가 있어 짧게 알린다.
void usage(const char* program) {
    std::fprintf(stderr,
                 "사용법: %s [--sequence-builder]\n"
                 "  --sequence-builder  시퀀스 편집기만 띄운다(캡처·BLE·판단 없음, 화면 빌드에서만)\n"
                 "환경 변수: PI_HID_CPU, PI_HID_ADAPTER, PI_HID_SIMULATE=1, PI_APP_ROOT, PI_UI_GL(desktop|gles)\n",
                 program);
}

}  // namespace

/*
 * (앱으로서 설명)
 *   이 함수의 블록 { ... } 안에서 SignalWatcher → App → UI 순으로 만들어지고, 블록을 나갈 때 역순으로 소멸한다.
 *   UI 빌드: 메인 스레드가 ui.run()(SDL/ImGui 렌더 루프)을 돌고, 엔진은 App 의 스레드가 돌린다.
 *   UI 없는 빌드: app.wait_shutdown() 으로 Ctrl+C 를 기다린다.
 * (언어/문법 설명)
 *   - int main(int argc, char** argv): argc 는 인자 수, argv 는 C 문자열 배열(argv[0] 은 프로그램 경로).
 *   - 반환값 0 은 성공, 2 는 사용법 오류(관례).
 */
int main(int argc, char** argv) {
    bool builder = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--sequence-builder") {
            builder = true;
        } else {
            usage(argv[0]);
            return arg == "--help" || arg == "-h" ? 0 : 2;
        }
    }
#ifndef PI_WITH_UI
    if (builder) {
        std::fprintf(stderr, "--sequence-builder 는 화면 빌드(PI_BUILD_UI=ON)에서만 쓸 수 있습니다.\n");
        return 2;
    }
#endif

    if (!builder) {
        // 스레드를 하나라도 만들기 전에 불러야 한다(affinity 는 새 스레드에 상속된다, Python run_pi_app.py 와 같은 순서).
        try {
            pi::adapters::reserve_input_cpu();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "HID CPU 예약 실패 · %s\n", error.what());
            return 1;
        }
    }

    const std::string root = pi::app::default_root();
    pi::app::AppOptions options = pi::app::options_from_environment(root);
#ifndef PI_WITH_UI
    // 화면이 없으면 로그 창 대신 stdout 에 쓴다(application.log 에는 어느 쪽이든 쓴다).
    options.echo_logs = true;
#endif

        // (언어/문법 설명) pi::bus::Bus bus; 처럼 스택에 만든 객체는 main 이 끝날 때 자동 소멸한다. App·UI 가 참조하므로 그들보다 먼저 만들고 나중에 없어져야 한다.
    pi::bus::Bus bus;
    int status = 0;
        // (언어/문법 설명) 이 { } 블록이 끝나면 signals·app·ui 가 역순으로 소멸한다. return 전에 모든 정리가 끝나게 하려는 범위 지정이다.
    {
        // 조립 중에 온 시그널도 Shutdown 으로 받도록 가장 먼저 설치한다(큐에 남았다가 엔진이 시작되면 처리된다).
        SignalWatcher signals(bus);
        pi::app::App app(bus, options, builder ? pi::app::AppMode::SequenceBuilder : pi::app::AppMode::Full);
#ifdef PI_WITH_UI
        pi::ui::UiOptions ui_options;
        ui_options.sequence_dir = root;
        if (builder) ui_options.mode = pi::ui::UiOptions::Mode::SequenceBuilder;
        // UI 는 구독을 등록하므로 엔진(dispatch)이 시작되기 전에 만든다.
        pi::ui::Application ui(bus, ui_options);
#endif
        app.start();
#ifdef PI_WITH_UI
        // SDL·ImGui 는 메인 스레드에서 돈다. 창을 닫으면 UI 가 Shutdown 을 보내고, 시그널로 Shutdown 이 오면 UI 가 끝난다.
        status = ui.run();
#endif
        app.wait_shutdown();
        stop_with_deadline(app);
        signals.stop();
    }
    return status;
}
