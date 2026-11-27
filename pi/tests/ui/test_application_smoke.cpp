/*
 * [파일 개요] tests/ui/test_application_smoke.cpp
 * (앱으로서 설명) 실제 화면 창(ui::Application: SDL2 + Dear ImGui + OpenGL)을 띄우는 연기(smoke) 테스트다.
 *   예시 메시지(UiView·로그·인터페이스 목록·미리보기 JPEG 등)를 넣고 몇 프레임을 그린 뒤, 창을 닫을 때 Shutdown 이 나가는지 본다.
 *   한글 글꼴 로드, OpenGL 이 없을 때의 대체 동작, 시퀀스 편집기 단독 모드(--sequence-builder)도 확인한다.
 * (개발지식을 위한 설명) 스모크 테스트는 세부 동작이 아니라 "켜지고 죽지 않는가"를 넓게 확인한다. 세부 UI 로직은 test_ui_model 이 본다.
 *   화면이 없는 CI·서버에서도 돌도록 headless(창 없음) 모드로 실행한다.
 *   EngineThread 가 별도 스레드에서 bus.dispatch 를 돌려 운영의 엔진 스레드를 흉내 낸다(UI 는 main 스레드, handler 는 엔진 스레드).
 * (언어/문법 설명) R"( ... )" 는 raw 문자열 리터럴이다. 따옴표·역슬래시를 이스케이프 없이 그대로 적을 수 있어 JSON 을 넣기 좋다.
 */
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>

#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"
#include "ui/application.hpp"

using nlohmann::json;
using namespace pi;

namespace {

/*
 * (개발지식을 위한 설명) EngineThread 는 RAII 로 스레드를 관리한다. 생성자에서 스레드를 시작하고, 소멸자에서 멈춤 표시 후 join 으로 끝나기를 기다린다.
 * (언어/문법 설명) std::atomic<bool> 은 여러 스레드가 락 없이 안전하게 읽고 쓰는 bool 이다. join 하지 않은 std::thread 가 소멸하면 프로그램이 종료(terminate)된다.
 *   멤버 초기화 목록에서 thread_ 를 람다로 바로 시작한다. 멤버 선언 순서(bus_, stop_, thread_)대로 초기화되므로 스레드가 시작할 때 bus_·stop_ 은 이미 준비되어 있다.
 */
class EngineThread {
public:
    explicit EngineThread(bus::Bus& bus) : bus_(bus), thread_([this] {
        while (!stop_) {
            bus_.wait(std::chrono::milliseconds(5));
            bus_.dispatch();
        }
    }) {}
    ~EngineThread() {
        stop_ = true;
        thread_.join();
        bus_.dispatch();
    }

private:
    bus::Bus& bus_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

void publish_sample_state(bus::Bus& bus) {
    msg::UiView view;
    view.stage = "전투 가능";
    view.reason = "필드";
    view.header = "캐릭터 1";
    view.frame_rate = 20;
    view.corner_records = {{"(1, 2) → (3, 4) · (2, 2)"}};
    view.entities = {msg::EntityRow{0x0102, "몬스터", "(10, 20)", "(1, 1)", "(900, 500)", "0.1s", "클릭 후보"}};
    bus.publish(view);
    bus.publish(msg::LogLine{"엔진 시작", "app"});
    bus.publish(msg::InterfacesListed{{"eth0", "wlan0"}, {"", ""}, ""});
    bus.publish(msg::HidStatus{});
    bus.publish(msg::FeedStatus{true, "연결됨"});
    json target = json::parse(R"({"lead_px": 200, "pan_ms": 50, "attack": [{"keyboard": "e"}], "return": [{"keyboard": "3"}]})");
    bus.publish(msg::BattleInputsView{json{{"start", json::array()}, {"targets", json::array({target, target, target})},
                                           {"retreat_gap_ms", 250},
                                           {"retreat", {{"open", json::array()}, {"click", json::array()}, {"confirm", json::array()}}}}});
    bus.publish(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true,
                                  json::parse(R"([{"name": "거상실행", "steps": [{"keyboard": "a"}]}])"), ""});
    cv::Mat image(72, 128, CV_8UC3, cv::Scalar(10, 200, 30));
    std::vector<std::uint8_t> jpeg;
    cv::imencode(".jpg", image, jpeg);
    bus.publish(msg::LatestPreview{msg::make_bytes(jpeg), 1});
    bus.publish(msg::CommandReply{1, false, "남의 답", ""});
}

}  // namespace

// (앱으로서 설명) 예시 메시지로 창 없이 몇 프레임을 그리고 끝에 Shutdown 을 보낸다.
TEST_CASE("Application runs headless frames with sample messages and publishes Shutdown at the end") {
    bus::Bus bus;
    bus::Recorder<msg::Shutdown> shutdowns(bus);
    bus::Recorder<msg::ListInterfaces> lists(bus);
    bus::Recorder<msg::SetVideoMode> modes(bus);
    ui::UiOptions options{PI_SOURCE_DIR "/no-such-font.ttc", PI_SOURCE_DIR};
    options.headless = true;
    options.max_frames = 30;
    ui::Application app(bus, options);
    publish_sample_state(bus);
    {
        EngineThread engine(bus);
        CHECK(app.run() == 0);
        CHECK(app.headless());
    }
    CHECK(shutdowns.size() == 1);
    CHECK(lists.size() == 1);
    CHECK(modes.size() == 1);
}

// (앱으로서 설명) 한글 글꼴(Noto CJK)이 설치되어 있으면 창 없이도 읽어 들인다.
TEST_CASE("Application loads the CJK font headless when it is installed") {
    const char* font = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
    bus::Bus bus;
    bus::Recorder<msg::Shutdown> shutdowns(bus);
    ui::UiOptions options{font, PI_SOURCE_DIR};
    options.headless = true;
    options.max_frames = 5;
    ui::Application app(bus, options);
    publish_sample_state(bus);
    {
        EngineThread engine(bus);
        CHECK(app.run() == 0);
    }
    CHECK(shutdowns.size() == 1);
}

// (앱으로서 설명) 비디오 드라이버에 OpenGL 이 없으면 headless 로 넘어가 앱이 죽지 않는다.
TEST_CASE("Application falls back to headless when the video driver has no OpenGL") {
    setenv("SDL_VIDEODRIVER", "dummy", 1);
    bus::Bus bus;
    bus::Recorder<msg::LogLine> logs(bus);
    ui::UiOptions options{PI_SOURCE_DIR "/no-such-font.ttc", PI_SOURCE_DIR};
    options.max_frames = 3;
    ui::Application app(bus, options);
    {
        EngineThread engine(bus);
        CHECK(app.run() == 0);
    }
    CHECK(app.headless());
    bool reported = false;
    for (const auto& line : logs.messages)
        if (line.text.find("창 없이 실행") != std::string::npos) reported = true;
    CHECK(reported);
}

// (앱으로서 설명) 다른 곳(시그널 등)에서 Shutdown 이 오면 UI 는 멈추고 Shutdown 을 또 보내지 않는다.
TEST_CASE("Application stops without publishing another Shutdown when one arrives from elsewhere") {
    bus::Bus bus;
    bus::Recorder<msg::Shutdown> shutdowns(bus);
    ui::UiOptions options{PI_SOURCE_DIR "/no-such-font.ttc", PI_SOURCE_DIR};
    options.headless = true;
    ui::Application app(bus, options);
    bus.publish(msg::Shutdown{});
    {
        EngineThread engine(bus);
        CHECK(app.run() == 0);
    }
    CHECK(shutdowns.size() == 1);
}

// (앱으로서 설명) 시퀀스 작성 도구 모드는 메인 창 없이 실행된다.
TEST_CASE("Sequence builder mode runs headless without the main window") {
    bus::Bus bus;
    bus::Recorder<msg::Shutdown> shutdowns(bus);
    ui::UiOptions options{PI_SOURCE_DIR "/no-such-font.ttc", PI_SOURCE_DIR};
    options.mode = ui::UiOptions::Mode::SequenceBuilder;
    options.headless = true;
    options.max_frames = 5;
    ui::Application app(bus, options);
    {
        EngineThread engine(bus);
        CHECK(app.run() == 0);
    }
    CHECK(shutdowns.size() == 1);
}
