// 휴대폰 패널 HTTP 테스트입니다. 실제 패널을 띄우고 HTTP 로 요청해, 엔진에 넘기는 명령과 응답을 확인한다.
// 엔진 대신 테스트가 MobileCommand·Save* 를 받아 답한다(엔진의 검증은 decide 테스트가 맡는다).
#ifdef PI_MOBILE_HTTP
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include <httplib.h>

#include "app/mobile_panel.hpp"
#include "bus/bus.hpp"
#include "decide/battle_inputs.hpp"
#include "messages/clock.hpp"
#include "messages/ui.hpp"

using namespace pi;
using Json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kToken = "test-token-0123456789";

// Panel 은 임시 설정 폴더로 패널을 띄우고, 버스를 돌리며 엔진처럼 명령에 답하는 테스트 도구다.
struct Panel {
    bus::Bus bus;
    fs::path dir;
    int port = 0;
    std::unique_ptr<app::MobilePanel> panel;
    std::thread pump;
    std::atomic<bool> running{true};
    std::mutex mutex;
    std::vector<msg::MobileCommand> commands;
    std::vector<Json> saved_battle, saved_reconnect, saved_input;
    int busy_replies = 0;  // 이만큼 먼저 '다른 시퀀스 실행 중' 으로 거절한다

    Panel() {
        static std::atomic<int> next{0};
        port = 18600 + static_cast<int>(::getpid() % 500) + next++;
        dir = fs::temp_directory_path() / ("pi-mobile-test-" + std::to_string(port));
        fs::create_directories(dir);
        std::ofstream(dir / "mobile.json") << Json{{"token", kToken}, {"bind", "127.0.0.1"}, {"port", port}}.dump();
        bus.subscribe<msg::MobileCommand>([this](const msg::MobileCommand& m) {
            std::lock_guard lock(mutex);
            commands.push_back(m);
            const bool busy = busy_replies > 0;
            if (busy) --busy_replies;
            bus.publish(msg::CommandReply{m.request_id, !busy, busy ? msg::kInputBusyError : "", ""});
        });
        bus.subscribe<msg::SaveBattleInputs>([this](const msg::SaveBattleInputs& m) {
            std::lock_guard lock(mutex);
            saved_battle.push_back(m.data);
            bus.publish(msg::CommandReply{m.request_id, true, "", ""});
        });
        bus.subscribe<msg::SaveReconnectSettings>([this](const msg::SaveReconnectSettings& m) {
            std::lock_guard lock(mutex);
            saved_reconnect.push_back(m.data);
            bus.publish(msg::CommandReply{m.request_id, true, "", ""});
        });
        bus.subscribe<msg::SaveInputSettings>([this](const msg::SaveInputSettings& m) {
            std::lock_guard lock(mutex);
            saved_input.push_back(m.data);
            bus.publish(msg::CommandReply{m.request_id, true, "", ""});
        });
        panel = app::MobilePanel::open(bus, PI_SOURCE_DIR, dir.string());
        REQUIRE(panel);
        pump = std::thread([this] {
            while (running) {
                bus.dispatch();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    ~Panel() {
        bus.publish(msg::Shutdown{});
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        running = false;
        pump.join();
        panel.reset();
        fs::remove_all(dir);
    }
    httplib::Result post(const std::string& path, const Json& body) {
        httplib::Client client("127.0.0.1", port);
        return client.Post(path, {{"Authorization", std::string("Bearer ") + kToken}}, body.dump(), "application/json");
    }
    httplib::Result get(const std::string& path) {
        httplib::Client client("127.0.0.1", port);
        return client.Get(path, {{"Authorization", std::string("Bearer ") + kToken}});
    }
    // publish 는 엔진이 보냈을 메시지를 넣고, 패널이 받을 때까지 버스를 한 번 돌린다.
    template <class M>
    void publish(M message) {
        bus.publish(std::move(message));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
};

}  // namespace

// (앱으로서 설명) 한글·영문이 섞인 문자열은 노트북 입력 모드 추정값에 맞춰 한/영 키를 끼워 보내고, 끝난 모드를 돌려준다.
TEST_CASE("mobile text input switches Hangul mode from the tracked estimate") {
    Panel p;
    const auto reply = p.post("/input", Json{{"kind", "text"}, {"text", "안녕 hi"}});
    REQUIRE(reply);
    REQUIRE(reply->status == 200);
    CHECK(Json::parse(reply->body)["ime"] == "en");
    std::lock_guard lock(p.mutex);
    REQUIRE(p.commands.size() == 1);
    const auto& steps = p.commands[0].steps;
    CHECK(steps[0] == Json{{"keyboard", "hangul"}});
    CHECK(steps[2]["keyboard_string"]["text"] == "안녕 ");
    CHECK(steps[4] == Json{{"keyboard", "hangul"}});
    CHECK(steps[6]["keyboard_string"]["text"] == "hi");
}

// (앱으로서 설명) 가상 키보드의 한/영 키는 추정값을 뒤집고, 추정값은 휴대폰에서 키 입력 없이 바로잡을 수 있다.
TEST_CASE("virtual keyboard hangul key flips the estimate and the phone can correct it") {
    Panel p;
    auto reply = p.post("/input", Json{{"kind", "keys"}, {"keys", {{{"key", "hangul"}}, {{"key", "a"}, {"mods", {"shift"}}}}}});
    REQUIRE(reply);
    REQUIRE(reply->status == 200);
    CHECK(Json::parse(reply->body)["ime"] == "ko");
    {
        std::lock_guard lock(p.mutex);
        REQUIRE(p.commands.size() == 1);
        CHECK(p.commands[0].steps == Json::parse(R"([{"keyboard":"hangul"},{"wait":35},{"keyboard":"shift+a"}])"));
    }
    reply = p.post("/input", Json{{"kind", "ime"}, {"korean", false}});
    REQUIRE(reply);
    CHECK(Json::parse(reply->body)["ime"] == "en");
    const auto state = p.get("/state");
    REQUIRE(state);
    CHECK(Json::parse(state->body)["ime"] == "en");
    std::lock_guard lock(p.mutex);
    CHECK(p.commands.size() == 1);
}

// (앱으로서 설명) 앞 입력이 HID 를 쓰는 동안 거절된 조이스틱 이동은 버리지 않고 잠시 뒤 다시 보낸다(로그 없이 조용히).
TEST_CASE("a joystick move refused while another input runs is retried quietly") {
    Panel p;
    {
        std::lock_guard lock(p.mutex);
        p.busy_replies = 2;
    }
    const auto reply = p.post("/input", Json{{"kind", "move"}, {"x", 100}, {"y", 200}});
    REQUIRE(reply);
    CHECK(reply->status == 200);
    std::lock_guard lock(p.mutex);
    REQUIRE(p.commands.size() == 3);
    CHECK(p.commands[2].quiet);
    CHECK(p.commands[2].steps == Json::parse(R"([{"goto":{"x":100,"y":200}}])"));
}

// (앱으로서 설명) 끌기는 누름·나눠 옮기기·뗌을 한 시퀀스로 보낸다(HID 는 시퀀스가 끝나면 버튼을 뗀다).
TEST_CASE("a drag is sent as one press-move-release sequence") {
    Panel p;
    const auto reply = p.post("/input", Json{{"kind", "drag"}, {"from", {{"x", 0}, {"y", 0}}}, {"to", {{"x", 800}, {"y", 400}}}});
    REQUIRE(reply);
    CHECK(reply->status == 200);
    std::lock_guard lock(p.mutex);
    REQUIRE(p.commands.size() == 1);
    const auto& steps = p.commands[0].steps;
    CHECK(steps[2] == Json{{"mousedown", 2}});
    CHECK(steps[steps.size() - 4] == Json{{"goto", {{"x", 800}, {"y", 400}}}});
    CHECK(steps.back() == Json{{"mouseup", 2}});
}

// (앱으로서 설명) 휴대폰 설정은 바꾼 숫자만 보내고, 패널이 Pi 의 현재 설정에 덮어써 저장 명령으로 넘긴다(시퀀스는 그대로).
TEST_CASE("mobile settings merge only the edited numbers into the current settings") {
    Panel p;
    CHECK(p.post("/settings/battle", Json{{"hp_offset_px", 150}})->status == 409);
    auto battle = decide::default_battle_inputs();
    p.publish(msg::BattleInputsView{battle});
    p.publish(msg::ReconnectSettingsView{Json{{"enabled", false}, {"interval_seconds", 3600}, {"sequence_1", "a.json"},
                                              {"sequence_2", "b.json"}, {"command", Json::array()},
                                              {"photo_delay_seconds", 1}, {"login_delay_seconds", 2}}});
    p.publish(msg::InputSettingsView{Json{{"priorities", {{"manual", 3}}}, {"sequences", Json::object()}}, Json(), {}});
    const auto settings = Json::parse(p.get("/settings")->body);
    CHECK(settings["battle"]["hp_offset_px"] == 100);
    CHECK(settings["battle"]["targets"].size() == 3);
    CHECK(settings["reconnect"]["sequence_1"] == "a.json");

    auto reply = p.post("/settings/battle", Json{{"hp_offset_px", 150}, {"targets", {{{"lead_px", 30}}}}, {"start", "x"}});
    REQUIRE(reply);
    CHECK(reply->status == 204);
    reply = p.post("/settings/reconnect", Json{{"enabled", true}, {"interval_seconds", 1800}});
    CHECK(reply->status == 204);
    reply = p.post("/settings/priorities", Json{{"priorities", {{"manual", 6}}}});
    CHECK(reply->status == 204);
    std::lock_guard lock(p.mutex);
    REQUIRE(p.saved_battle.size() == 1);
    CHECK(p.saved_battle[0]["hp_offset_px"] == 150);
    CHECK(p.saved_battle[0]["targets"][0]["lead_px"] == 30);
    CHECK(p.saved_battle[0]["targets"][0]["pan_ms"] == battle["targets"][0]["pan_ms"]);
    CHECK(p.saved_battle[0]["start"] == battle["start"]);
    REQUIRE(p.saved_reconnect.size() == 1);
    CHECK(p.saved_reconnect[0]["enabled"] == true);
    CHECK(p.saved_reconnect[0]["sequence_2"] == "b.json");
    REQUIRE(p.saved_input.size() == 1);
    CHECK(p.saved_input[0]["priorities"]["manual"] == 6);
}
#endif
