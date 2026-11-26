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
