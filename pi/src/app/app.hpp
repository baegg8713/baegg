/*
 * [파일 개요] src/app/app.hpp — 조립 지점(Composition Root)이자 엔진 루프인 App
 *
 * (앱으로서 설명)
 *   pi_app 의 "몸통". App 은 다음 부품을 모두 만들어 같은 Bus 에 붙인다:
 *     StorageAdapter(파일) → CaptureAdapter(패킷 캡처) → PacketInterpreter(패킷 해석) → StateModel(상태)
 *     → FrameInterpreter(영상 판독) → DecisionEngine(판단) → ScreenAdapter(노트북 화면 수신) → HidAdapter(블루투스 입력).
 *   그리고 엔진 스레드 하나를 띄워 10ms 마다 Tick 을 publish 하고 bus.dispatch 를 돌린다. 모든 계층의 handler 가 이 스레드에서 실행된다.
 *   종료 때는 정해진 순서(캡처 → HID 키 해제 → 화면 → 판독 → 저장)로 스레드를 멈춘다.
 *
 * (개발지식을 위한 설명)
 *   - Composition Root: 객체 그래프를 만드는 곳을 한 곳으로 모으는 설계. 각 계층은 서로를 모르고 App 만 모두를 안다.
 *     그래서 계층 규칙(tools/check_layers.cmake)상 app/ 만 모든 계층 헤더를 include 할 수 있다.
 *   - 생명주기(lifecycle) 관리: 생성(구독 등록) → start(스레드 시작) → Shutdown → stop(역순 정리). 종료 순서가 중요한 이유는
 *     HID 가 "눌린 키를 떼고" BlueZ 등록을 푼 뒤에 끝나야 노트북에 키가 눌린 채 남지 않기 때문이다.
 *   - 소멸자에서 stop() 을 불러 예외로 빠져나가도 정리가 되게 한다(RAII).
 *
 * (언어/문법 설명)
 *   - 전방 선언(forward declaration): class PacketInterpreter; 처럼 이름만 알려 두면 unique_ptr<T> 멤버를 헤더에 둘 수 있고,
 *     무거운 헤더를 include 하지 않아 컴파일이 빨라진다(실제 정의는 app.cpp 에서 include).
 *     단, unique_ptr<불완전 타입> 의 소멸자는 타입이 완전한 곳(app.cpp)에서 만들어져야 하므로 ~App() 을 .cpp 에 정의한다.
 *   - std::atomic<bool>: 락 없이 여러 스레드가 안전하게 읽고 쓰는 변수.
 *   - std::thread: OS 스레드. join 하기 전에 소멸하면 std::terminate 로 프로그램이 죽으므로 반드시 join 한다.
 */
// 조립 지점입니다: 모든 계층과 adapter 를 버스 하나에 붙이고, 엔진 스레드가 Tick 을 만들며 bus.dispatch 를 돈다.
// 원본: legacy/pi_app/ui.py(Application.__init__·poll·close·finish_close)의 조립·주기·종료 부분.
// 계층 규칙상 모든 계층의 헤더를 include 할 수 있는 곳은 여기(app)와 tools 뿐이다(tools/check_layers.cmake).
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "app/app_options.hpp"
#include "bus/bus.hpp"
#include "messages/clock.hpp"

// (언어/문법 설명) 아래 네 블록은 전방 선언이다. 각 네임스페이스에 "이런 클래스가 있다" 고만 알린다.
namespace pi::interpret {
class PacketInterpreter;
class FrameInterpreter;
}  // namespace pi::interpret
namespace pi::state {
class StateModel;
}
namespace pi::decide {
class DecisionEngine;
}
namespace pi::adapters {
class CaptureAdapter;
class ScreenAdapter;
class HidAdapter;
class StorageAdapter;
}  // namespace pi::adapters

namespace pi::app {

// (앱으로서 설명) Full=전체 앱, SequenceBuilder=`sh start_pi.sh --sequence-builder` 로 띄우는 시퀀스 편집기 전용 모드(StorageAdapter 만 조립).
// AppMode 는 무엇을 조립할지입니다.
// SequenceBuilder 는 Python sequence_builder.py 처럼 캡처·BLE·판단 없이 시퀀스 편집기(파일 읽기·쓰기)만 띄우는 실행이다.
enum class AppMode { Full, SequenceBuilder };
class MobilePanel;

/*
 * (앱으로서 설명) main.cpp 가 Bus → App → (UI) 순으로 만들고 app.start() → ui.run() → app.wait_shutdown() → stop 순으로 쓴다.
 * (개발지식을 위한 설명)
 *   Tick 을 만드는 유일한 곳(make_tick)이라 "시계를 읽는 곳" 이 app 한 곳뿐이다. 다른 계층은 시간도 메시지로 받는다.
 * (언어/문법 설명)
 *   static 멤버 함수 make_tick: 객체 없이 App::make_tick(n) 으로 부를 수 있다(this 가 없다).
 *   const 멤버 함수 안에서 atomic 의 load() 를 부르는 것은 상태를 바꾸지 않으므로 허용된다.
 */
// App 은 버스에 붙는 모든 부품의 주인이자 엔진 루프입니다.
// 부품끼리는 서로를 모르므로 생성·시작·종료 순서를 정하는 곳이 한 곳 있어야 하고, 그곳이 이 클래스다.
//
// 기동(Python Application.__init__ 순서): 저장(설정·로그 디렉터리) → 캡처 → 해석 → 상태 → 판단 → 화면 수신 → HID 를 만들고(구독 등록),
// start() 가 시작 로그와 ReloadConfigs(설정 읽기)를 보낸 뒤 엔진 스레드를 띄운다. UI 는 main 이 App 생성 뒤·start 전에 만든다.
// 종료: 누군가 msg::Shutdown 을 보내면(UI 창 닫기·SIGINT/SIGTERM) 계층마다 정리(입력 취소·HID Quit·진단 닫기)를 하고 엔진 루프가 끝난다.
// 그다음 stop() 이 캡처 → HID(키 해제·BlueZ 해제까지 기다림) → 화면 수신 → 프레임 해석 순서로 스레드를 멈추고,
// 그동안 쌓인 메시지(로그·취소 결과)를 마저 처리한 뒤 마지막으로 저장 adapter 를 멈춰 로그를 다 쓰게 한다.
class App {
public:
    // App 은 mode 에 맞는 부품을 만들어 버스에 구독을 등록합니다(아직 스레드에서 dispatch 하지 않는다).
    // 구독은 dispatch 가 시작되기 전에만 바꿀 수 있으므로(bus.hpp), UI 처럼 다른 구독자도 start() 전에 붙여야 한다.
        // (언어/문법 설명) AppOptions options 를 값으로 받아 생성자에서 std::move 로 멤버에 옮긴다(sink argument). mode 는 기본 인자 Full.
    App(bus::Bus& bus, AppOptions options, AppMode mode = AppMode::Full);
    // ~App 은 stop() 과 같습니다.
    // 예외로 main 을 빠져나가도 HID 키 해제와 스레드 join 을 건너뛰지 않게 한다.
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    // start 는 시작 로그·ReloadConfigs 를 보내고 엔진 스레드를 띄웁니다. 한 번만 부른다.
    // 설정은 저장 adapter 가 작업 스레드에서 읽어 ConfigLoaded 로 보내므로, 각 계층은 기본값으로 시작했다가 곧 받은 값으로 바뀐다.
    void start();

    // wait_shutdown 은 엔진 루프가 msg::Shutdown 을 처리하고 끝날 때까지 기다립니다. 반환: 끝났는지(timeout 이면 false).
    // 화면 없는 실행에서 main 이 시그널로 Shutdown 이 올 때까지 기다리는 데 쓴다.
        // (언어/문법 설명) std::optional<std::chrono::milliseconds> timeout = std::nullopt : "시간 제한 없음" 을 nullopt 로 표현한다.
    bool wait_shutdown(std::optional<std::chrono::milliseconds> timeout = std::nullopt);

    // stop 은 엔진 스레드와 모든 adapter 스레드를 멈추고 join 합니다. 여러 번 불러도 된다.
    // Shutdown 이 아직 없었으면 먼저 보내, 어떤 경로로 끝나든 계층마다 같은 정리(입력 취소·키 해제)를 거치게 한다.
    void stop();

    // shutdown_seen 은 엔진 루프가 msg::Shutdown 을 처리했는지입니다.
    // 테스트·진단이 종료 요청이 엔진까지 닿았는지 확인하게 한다.
    bool shutdown_seen() const { return shutdown_.load(); }

    // engine_running 은 엔진 스레드가 아직 도는지입니다(테스트용).
    // Shutdown 뒤 엔진 루프가 실제로 끝나는지 확인하게 한다.
    bool engine_running() const { return engine_running_.load(); }

    // screen_port 는 화면 adapter 가 실제로 바인드한 포트입니다(없거나 실패면 0).
    // 통합 테스트가 port 0(임의 포트)으로 띄운 수신기에 가짜 노트북 송신기를 붙이는 데 쓴다.
    std::uint16_t screen_port() const;

    // make_tick 은 지금 시각으로 msg::Tick 하나를 만듭니다(steady·system 시계를 같은 순간에 읽는다).
    // 계층은 시계를 읽지 않고 이 값만 쓰므로, 두 시계를 한 곳에서만 읽어 같은 Tick 안의 값이 같은 순간이 되게 한다.
    static msg::Tick make_tick(std::uint64_t sequence);

private:
    // engine_loop 는 엔진 스레드 본체입니다: 주기마다 Tick 을 보내고, 그 사이에는 메시지가 오면 깨어나 dispatch 한다.
    // 계층의 handler 가 모두 이 스레드에서만 불리므로 계층 내부에 락이 필요 없다(bus.hpp 규칙).
    void engine_loop();
    // dispatch_safely 는 bus.dispatch 를 부르고 handler 에서 새어 나온 예외를 로그로 바꿉니다.
    // 계층은 예외를 경계 밖으로 넘기지 않는 것이 규칙이지만, 실수 하나로 엔진 스레드가 죽어 입력이 멈추지 않게 마지막으로 막는다.
    void dispatch_safely();
    // log 는 조립 지점의 로그 한 줄을 msg::LogLine(source="app")으로 냅니다.
    // 조립 지점도 파일을 직접 쓰지 않고 저장 adapter·UI 가 받는 같은 경로로 남긴다.
    void log(const std::string& text);

        // (언어/문법 설명) bus::Bus& bus_ : 참조 멤버. App 은 Bus 를 소유하지 않고 빌려 쓴다(Bus 는 main 이 App 보다 먼저 만들고 나중에 없앤다).
    bus::Bus& bus_;
    AppOptions options_;
    AppMode mode_;

    // 부품. 선언 순서가 생성 순서이고, 소멸은 stop() 이 정한 순서로 스레드를 멈춘 뒤 역순으로 한다.
        // (언어/문법 설명) std::unique_ptr<T>: 단독 소유 스마트 포인터. App 이 소멸하면 자동으로 delete 된다. 복사는 안 되고 이동만 된다.
        // (언어/문법 설명) 멤버는 선언 순서대로 생성되고 그 역순으로 소멸한다. 그래서 이 순서가 의미를 가진다.
    std::unique_ptr<adapters::StorageAdapter> storage_;
    std::unique_ptr<adapters::CaptureAdapter> capture_;
    std::unique_ptr<interpret::PacketInterpreter> packets_;
    std::unique_ptr<state::StateModel> state_;
    std::unique_ptr<interpret::FrameInterpreter> frames_;
    std::unique_ptr<decide::DecisionEngine> decide_;
    std::unique_ptr<adapters::ScreenAdapter> screen_;
    std::unique_ptr<adapters::HidAdapter> hid_;
    std::unique_ptr<MobilePanel> mobile_;

        // (언어/문법 설명) std::atomic<bool> shutdown_{false}: 엔진 스레드와 다른 스레드가 같이 읽고 쓰는 플래그. 중괄호 초기화로 false.
        // (개발지식을 위한 설명) done_mutex_ + done_wake_ + engine_done_ 는 "엔진 루프가 끝났다" 를 기다리는 조건 변수 세트다(wait_shutdown 이 사용).
    std::atomic<bool> shutdown_{false};
    std::atomic<bool> engine_running_{false};
    std::mutex done_mutex_;
    std::condition_variable done_wake_;
    bool engine_done_ = false;
    bool started_ = false;
    bool stopped_ = false;
    std::uint64_t tick_sequence_ = 0;
    std::thread engine_;
};

}  // namespace pi::app
