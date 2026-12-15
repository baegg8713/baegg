/*
 * [파일 개요] tests/ui/test_ui_model.cpp
 * (앱으로서 설명) UiModel 은 화면(ImGui)이 그리는 값과 버튼 동작을 가진 "화면 두뇌"다. 버스 메시지를 받아 표시할 문자열을 만들고,
 *   버튼을 누르면 StartHunting·StartCapture·RunSequence 같은 명령 메시지를 낸다. 이 파일은 그 흐름을 창 없이 시험한다.
 * (개발지식을 위한 설명) 운영에서는 엔진 스레드의 handler 가 Inbox 에 메시지를 복사해 두고, 렌더 루프(main 스레드)가 drain 해서
 *   UiModel.apply 로 반영한다(스레드 사이를 우편함으로 잇는 구조). pump() 가 그 과정을 한 스레드에서 차례로 재현한다:
 *   bus.dispatch → inbox.drain → model.apply 를 메시지가 없을 때까지(최대 10회) 되풀이.
 *   시각 문자열은 make_model 에서 "12:00:00" 을 돌려주는 람다를 주입해 고정한다(시계 주입으로 결정적 테스트).
 *   보낸 명령은 Recorder 로 보고, 처리 계층의 답(CommandReply)은 테스트가 직접 publish 한다.
 * (언어/문법 설명) using pi::bus::Recorder; 처럼 using 선언으로 이름 하나만 가져올 수도 있다.
 */
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "bus/bus.hpp"
#include "common/input_settings.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/state.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"
#include "ui/inbox.hpp"
#include "ui/model.hpp"

using nlohmann::json;
using namespace pi;
using pi::bus::Recorder;
using pi::ui::UiModel;

namespace {

UiModel make_model(bus::Bus& bus) {
    // (언어/문법 설명) [] { ... } 는 아무것도 캡처하지 않는 람다다. std::function<std::string()> 같은 인자로 넘긴다.
    return UiModel(bus, "/seq", [] { return std::string("12:00:00"); });
}

void pump(bus::Bus& bus, ui::Inbox& inbox, UiModel& model) {
    for (int round = 0; round < 10; round++) {
        bus.dispatch();
        auto items = inbox.drain();
        if (items.empty()) return;
        for (const auto& item : items) model.apply(item);
    }
}

msg::UiView basic_view() {
    msg::UiView view;
    view.stage = "전투 가능";
    view.reason = "필드";
    view.header = "캐릭터 1 | 위치 (1, 2)";
    view.click_offset = -80;
    return view;
}

json default_battle_inputs() {
    json target = json::parse(
        R"({"lead_px": 200, "pan_ms": 50, "attack": [{"wait": 35}, {"keyboard": "e"}, {"wait": 2000}], "return": [{"keyboard": "3"}, {"wait": 50}, {"keyboard": "3"}]})");
    return json{{"start", json::parse(R"([{"keyboard": "q"}, {"wait": 10}, {"goto": "inward"}, {"wait": 10}, {"click": 1}])")},
                {"targets", json::array({target, target, target})},
                {"retreat_gap_ms", 250},
                {"retreat", json::parse(R"({"open": [{"keyboard": "esc"}], "click": [{"goto": {"x": 960, "y": 540}}, {"wait": 35}, {"click": 2}], "confirm": [{"keyboard": "enter"}]})")}};
}

}  // namespace

// (앱으로서 설명) Inbox 는 UI 가 쓰는 메시지만 순서대로 복사하고 관계없는 설정은 건너뛴다.
TEST_CASE("Inbox copies UI messages in order and skips unrelated configs") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    bus.publish(msg::LogLine{"a", ""});
    bus.publish(msg::ConfigLoaded{msg::ConfigName::Mapping, true, json::object(), ""});
    bus.publish(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, json::array(), ""});
    bus.publish(msg::Shutdown{});
    bus.dispatch();
    auto items = inbox.drain();
    REQUIRE(items.size() == 3);
    CHECK(std::holds_alternative<msg::LogLine>(items[0]));
    CHECK(std::holds_alternative<msg::ConfigLoaded>(items[1]));
    CHECK(std::holds_alternative<msg::Shutdown>(items[2]));
    CHECK(inbox.drain().empty());
}

// (앱으로서 설명) UI 시작 때 인터페이스 목록을 묻는다. 영상 모드는 판단 계층의 기본값('자동')을 그대로 쓴다.
TEST_CASE("start asks for interfaces and leaves the video mode at the engine default") {
    bus::Bus bus;
    Recorder<msg::ListInterfaces> lists(bus);
    Recorder<msg::SetVideoMode> modes(bus);
    UiModel model = make_model(bus);
    model.start();
    bus.dispatch();
    CHECK(lists.size() == 1);
    CHECK(modes.empty());
}

// (앱으로서 설명) 사냥 버튼은 최소 포만감을 담아 StartHunting 을 보내고 성공하면 로그를 남긴다.
TEST_CASE("toggle_hunt sends StartHunting with the minimum satiety and logs on success") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::StartHunting> starts(bus);
    UiModel model = make_model(bus);
    model.satiety_text = " 30 ";
    model.toggle_hunt();
    pump(bus, inbox, model);
    REQUIRE(starts.size() == 1);
    CHECK(starts.last().min_satiety == 30);
    bus.publish(msg::CommandReply{starts.last().request_id, true, "", ""});
    pump(bus, inbox, model);
    REQUIRE_FALSE(model.log_lines.empty());
    CHECK(model.log_lines.back() == "12:00:00 자동 우클릭 켜짐 · 전투 종료 후에도 유지");
}

// (앱으로서 설명) 포만감 입력이 숫자가 아니면 오류를 보이고 아무것도 보내지 않는다.
TEST_CASE("toggle_hunt shows an error and sends nothing when the satiety is not a number") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::StartHunting> starts(bus);
    UiModel model = make_model(bus);
    model.satiety_text = "abc";
    model.toggle_hunt();
    pump(bus, inbox, model);
    CHECK(starts.empty());
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.front().title == "오류");
    CHECK(model.popups.front().text == "invalid literal for int() with base 10: 'abc'");
    CHECK(model.log_lines.back() == "12:00:00 invalid literal for int() with base 10: 'abc'");
}

// (앱으로서 설명) 사냥 중에 다시 누르면 입력을 멈춘다(토글).
TEST_CASE("toggle_hunt stops inputs while hunting") {
    bus::Bus bus;
    Recorder<msg::StopInputs> stops(bus);
    Recorder<msg::StartHunting> starts(bus);
    UiModel model = make_model(bus);
    msg::UiView view = basic_view();
    view.hunting = true;
    view.hunting_reason = "사냥 중";
    model.apply(view);
    CHECK(model.toggle_text() == "자동 우클릭 끄기");
    CHECK(model.reason_text == "사냥 중");
    model.toggle_hunt();
    bus.dispatch();
    CHECK(stops.size() == 1);
    CHECK(starts.empty());
    CHECK(model.reason_text == "입력 중단");
}

// (앱으로서 설명) 실패한 명령 답은 로그와 함께 명령 제목이 붙은 팝업을 띄운다.
TEST_CASE("a failed CommandReply logs the error and opens a popup with the command title") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::CornerBegin> begins(bus);
    UiModel model = make_model(bus);
    model.corner_begin();
    pump(bus, inbox, model);
    REQUIRE(begins.size() == 1);
    bus.publish(msg::CommandReply{begins.last().request_id, false, "캡처를 먼저 시작하세요.", ""});
    pump(bus, inbox, model);
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.front().title == "오류");
    CHECK(model.popups.front().text == "캡처를 먼저 시작하세요.");
    CHECK(model.log_lines.back() == "12:00:00 캡처를 먼저 시작하세요.");
}

// (앱으로서 설명) 모르는 request_id 의 답은 무시한다(request_id 로 요청과 답을 짝짓는다).
TEST_CASE("CommandReply for an unknown request is ignored") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    model.apply(msg::CommandReply{12345, false, "남의 명령", ""});
    CHECK(model.popups.empty());
}

// (앱으로서 설명) 인터페이스 목록이 오면 eth0(노트북 연결)을 먼저 고른다.
TEST_CASE("InterfacesListed selects the eth0 interface first") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    model.apply(msg::InterfacesListed{{"wlan0", "eth0", "lo"}, {"", "노트북", ""}, ""});
    CHECK(model.selected_interface == "eth0");
    REQUIRE(model.interfaces.size() == 3);
    CHECK(model.interfaces[1].label == "eth0 (노트북)");
    model.selected_interface = "lo";
    model.apply(msg::InterfacesListed{{"wlan0", "eth0", "lo"}, {}, ""});
    CHECK(model.selected_interface == "lo");
    model.apply(msg::InterfacesListed{{"wlan0"}, {}, ""});
    CHECK(model.selected_interface == "wlan0");
}

// (앱으로서 설명) 캡처 시작은 인터페이스가 있어야 하고 서버 주소의 공백을 지워 보낸다.
TEST_CASE("start_capture requires an adapter and sends no server filter") {
    bus::Bus bus;
    Recorder<msg::StartCapture> starts(bus);
    UiModel model = make_model(bus);
    model.start_capture();
    bus.dispatch();
    CHECK(starts.empty());
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.front().text == "어댑터를 선택하세요.");
    model.selected_interface = "eth0";
    model.start_capture();
    bus.dispatch();
    REQUIRE(starts.size() == 1);
    CHECK(starts.last().interface_name == "eth0");
    CHECK(starts.last().server.empty());
}

// (앱으로서 설명) 캡처 중지는 보정 기록 취소 → 입력 중지 → 캡처 중지 순서로 명령을 보낸다.
TEST_CASE("stop_capture cancels the corner record, stops inputs and stops the capture in that order") {
    bus::Bus bus;
    std::vector<std::string> order;
    bus.subscribe<msg::CornerCancel>([&](const msg::CornerCancel&) { order.push_back("cancel"); });
    bus.subscribe<msg::StopInputs>([&](const msg::StopInputs&) { order.push_back("stop_inputs"); });
    bus.subscribe<msg::StopCapture>([&](const msg::StopCapture&) { order.push_back("stop_capture"); });
    UiModel model = make_model(bus);
    model.stop_capture();
    bus.dispatch();
    CHECK(order == std::vector<std::string>{"cancel", "stop_inputs", "stop_capture"});
}

// (앱으로서 설명) BLE 끊기는 입력을 멈추고 HID 서비스를 멈춘다.
TEST_CASE("ble_disconnect stops inputs and stops the HID service") {
    bus::Bus bus;
    Recorder<msg::StopInputs> stops(bus);
    Recorder<msg::HidControl> controls(bus);
    UiModel model = make_model(bus);
    model.ble_start();
    model.ble_disconnect();
    bus.dispatch();
    CHECK(stops.size() == 1);
    REQUIRE(controls.size() == 2);
    CHECK(controls.messages[0].action == msg::HidControl::Action::Start);
    CHECK(controls.messages[1].action == msg::HidControl::Action::Stop);
}

// (앱으로서 설명) 마우스 테스트는 화면 중앙으로 goto 하나를 실행한다.
TEST_CASE("test_mouse runs a single goto to the screen center") {
    bus::Bus bus;
    Recorder<msg::RunSequence> runs(bus);
    UiModel model = make_model(bus);
    model.test_mouse();
    bus.dispatch();
    REQUIRE(runs.size() == 1);
    CHECK(runs.last().steps == json::parse(R"([{"goto": {"x": 960, "y": 540}}])"));
}

// (앱으로서 설명) 상태 줄은 단계·거절 표시·사유·머리글을 Python 판과 같이 잇는다.
TEST_CASE("status line joins stage, rejection tag, reason and header like Python") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    CHECK(model.status_text() == "엔진 상태 대기 중");
    msg::UiView view = basic_view();
    view.rejection_tag = "[전투 거부(1,2)]";
    model.apply(view);
    CHECK(model.status_text() == "[전투 가능] [전투 거부(1,2)] 필드 | 캐릭터 1 | 위치 (1, 2)");
}

// (앱으로서 설명) 단계 변경 로그는 판단 계층이 남기므로 UI 가 중복으로 남기지 않는다.
TEST_CASE("a stage change is not logged again by the ui because the decision layer logs it") {
    bus::Bus bus;
    Recorder<msg::LogLine> logs(bus);
    UiModel model = make_model(bus);
    model.apply(basic_view());
    msg::UiView battle = basic_view();
    battle.stage = "전투";
    battle.reason = "";
    model.apply(battle);
    bus.dispatch();
    CHECK(logs.empty());
}

// (앱으로서 설명) 거절 14 정지 상태면 사유 줄을 그 안내로 덮는다.
TEST_CASE("rejection pause overrides the reason line") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    msg::UiView view = basic_view();
    view.rejection_paused = true;
    view.hunting = true;
    view.hunting_reason = "사냥 중";
    model.apply(view);
    CHECK(model.reason_text == "전투 거절 14 · 게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.");
}

// (앱으로서 설명) 사냥이 스스로 꺼지면 그 이유가 계속 보인다.
TEST_CASE("the hunting reason stays visible when hunting stops by itself") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    msg::UiView view = basic_view();
    view.hunting = true;
    view.hunting_reason = "사냥 중";
    model.apply(view);
    view.hunting = false;
    view.hunting_reason = "포만감 부족으로 자동 우클릭 중지";
    model.apply(view);
    CHECK(model.reason_text == "포만감 부족으로 자동 우클릭 중지");
    view.hunting_reason = "다른 문구";
    model.apply(view);
    CHECK(model.reason_text == "포만감 부족으로 자동 우클릭 중지");
}

// (앱으로서 설명) BLE 줄은 HidStatus 를 Python 식 True/False 단어로 보이고 CPU 확인을 기다린다.
TEST_CASE("BLE line uses HidStatus with Python bool words and waits for the CPU") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    CHECK(model.ble_text() == "BLE 꺼짐");
    msg::HidStatus status;
    status.running = true;
    status.keyboard = true;
    model.apply(status);
    CHECK(model.ble_text() == "광고 True · 마우스 False · 키보드 True · 입력 CPU 대기");
    status.io_cpu = 3;
    model.apply(status);
    CHECK(model.ble_text() == "광고 True · 마우스 False · 키보드 True · 입력 CPU 3");
}

// (앱으로서 설명) 노트북 연결 줄은 연결 상태 문구만 보인다.
TEST_CASE("laptop line shows only the connection state") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    model.apply(msg::FeedStatus{true, "연결됨"});
    CHECK(model.screen_detail_text() == "노트북 · 연결됨");
}

// (앱으로서 설명) 보정·좌상단 기록 줄은 UiView 를 따른다.
TEST_CASE("mapping and corner lines follow the view") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    CHECK(model.mapping_info_text() == "보정 필요");
    CHECK(model.corner_info_text() == "저장된 이동 기록 0개");
    msg::UiView view = basic_view();
    view.mapping_ready = true;
    view.mapping_method = "corner_estimate";
    view.corner_records = {{"(1, 2) → (3, 4) · (2, 2)"}, {"b"}};
    model.apply(view);
    CHECK(model.mapping_info_text() == "보정 완료 · 좌상단 이동 기반 추정");
    CHECK(model.corner_info_text() == "저장된 이동 기록 2개");
    view.mapping_method = "manual";
    view.corner_message = "기록 중";
    model.apply(view);
    CHECK(model.mapping_info_text() == "보정 완료");
    CHECK(model.corner_info_text() == "기록 중");
}

// (앱으로서 설명) Y 클릭 보정 값을 검증해 보내고 부호 있는 값으로 로그를 남긴다.
TEST_CASE("click offset is validated, sent and logged with a signed value") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::SetClickOffset> offsets(bus);
    UiModel model = make_model(bus);
    model.apply(basic_view());
    CHECK(model.offset_text == "-80.0");
    model.offset_text = "nan";
    model.save_click_offset();
    pump(bus, inbox, model);
    CHECK(offsets.empty());
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.front().text == "Y 보정은 유한한 숫자여야 합니다.");
    model.offset_text = "-70";
    model.save_click_offset();
    pump(bus, inbox, model);
    REQUIRE(offsets.size() == 1);
    CHECK(offsets.last().offset == -70.0);
    bus.publish(msg::CommandReply{offsets.last().request_id, true, "", ""});
    pump(bus, inbox, model);
    CHECK(model.log_lines.back() == "12:00:00 우클릭 출력 Y 보정 -70픽셀 저장 · 매핑 계수는 변경하지 않음");
}

// (앱으로서 설명) 보정 초기화는 ResetMapping 을 보내고 기본 보정 문자열로 되돌린다.
TEST_CASE("reset_mapping sends ResetMapping and restores the default offset text") {
    bus::Bus bus;
    Recorder<msg::ResetMapping> resets(bus);
    UiModel model = make_model(bus);
    model.offset_text = "-100";
    model.reset_mapping();
    bus.dispatch();
    CHECK(resets.size() == 1);
    CHECK(model.offset_text == "-80");
}

// (앱으로서 설명) 미리보기는 고른 엔티티가 필요하고, 그 엔티티가 사라지면 선택을 지운다.
TEST_CASE("preview needs a selected entity and the selection clears when the entity disappears") {
    bus::Bus bus;
    Recorder<msg::PreviewTarget> previews(bus);
    UiModel model = make_model(bus);
    model.preview_selected();
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.front().text == "객체를 먼저 선택하세요.");
    msg::UiView view = basic_view();
    view.entities = {msg::EntityRow{0x1234, "몬스터", "", "", "", "", ""}};
    model.apply(view);
    model.selected_entity = 0x1234;
    model.preview_selected();
    bus.dispatch();
    REQUIRE(previews.size() == 1);
    CHECK(previews.last().entity_id == 0x1234);
    view.entities.clear();
    model.apply(view);
    CHECK_FALSE(model.selected_entity.has_value());
}

// (앱으로서 설명) 보정 기록 삭제는 선택한 번호를 쓰고, 전체 지우기는 진행 중 기록부터 취소한다.
TEST_CASE("corner record deletion uses the selected index and clearing cancels first") {
    bus::Bus bus;
    std::vector<std::string> order;
    bus.subscribe<msg::CornerDeleteRecord>(
        [&](const msg::CornerDeleteRecord& m) { order.push_back("delete " + std::to_string(m.index)); });
    bus.subscribe<msg::CornerCancel>([&](const msg::CornerCancel&) { order.push_back("cancel"); });
    bus.subscribe<msg::CornerClearRecords>([&](const msg::CornerClearRecords&) { order.push_back("clear"); });
    UiModel model = make_model(bus);
    msg::UiView view = basic_view();
    view.corner_records = {{"a"}, {"b"}};
    model.apply(view);
    model.corner_delete_selected();
    model.selected_corner_record = 1;
    model.corner_delete_selected();
    model.corner_clear();
    bus.dispatch();
    CHECK(order == std::vector<std::string>{"delete 1", "cancel", "clear"});
}

// (앱으로서 설명) 사망·귓속말 확인 같은 수동 표시 버튼은 값 없이 토글한다.
TEST_CASE("manual flag buttons toggle without a value") {
    bus::Bus bus;
    Recorder<msg::SetManualFlag> flags(bus);
    UiModel model = make_model(bus);
    model.toggle_flag(msg::SetManualFlag::Flag::Dead);
    model.toggle_flag(msg::SetManualFlag::Flag::CheckingWhisper);
    bus.dispatch();
    REQUIRE(flags.size() == 2);
    CHECK(flags.messages[0].flag == msg::SetManualFlag::Flag::Dead);
    CHECK_FALSE(flags.messages[0].value.has_value());
    CHECK(flags.messages[1].flag == msg::SetManualFlag::Flag::CheckingWhisper);
}

// (앱으로서 설명) 로그 창은 600줄을 넘으면 가장 오래된 99줄을 지운다.
TEST_CASE("log window keeps at most 600 lines by dropping the oldest 99") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    for (int i = 0; i < 601; i++) model.apply(msg::LogLine{std::to_string(i), ""});
    REQUIRE(model.log_lines.size() == 502);
    CHECK(model.log_lines.front() == "12:00:00 99");
    CHECK(model.log_lines.back() == "12:00:00 600");
}

// (앱으로서 설명) 창 닫기는 Shutdown 을 한 번만 보낸다.
TEST_CASE("request_close publishes Shutdown once") {
    bus::Bus bus;
    Recorder<msg::Shutdown> shutdowns(bus);
    UiModel model = make_model(bus);
    model.request_close();
    model.request_close();
    bus.dispatch();
    CHECK(shutdowns.size() == 1);
}

// (앱으로서 설명) 시퀀스 버튼 파일은 모두 맞을 때만 읽고, 하나라도 틀리면 파일 전체를 거부한다.
TEST_CASE("sequence buttons load valid lists and reject the whole file on one bad item") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    CHECK(model.sequence_buttons_message() == "버튼 목록 읽는 중…");
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true,
                                  json::parse(R"([{"name": "거상", "steps": [{"keyboard": "a"}]}])"), ""});
    REQUIRE(model.buttons.size() == 1);
    CHECK(model.buttons[0].name == "거상");
    CHECK(model.sequence_buttons_message().empty());
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true,
                                  json::parse(R"([{"name": "a", "steps": [{"keyboard": "a"}]}, {"name": " ", "steps": []}])"), ""});
    CHECK(model.buttons.empty());
    CHECK(model.sequence_buttons_message() == "버튼 JSON 읽기 실패 · 버튼 이름이 비어 있습니다.");
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, json::object(), ""});
    CHECK(model.sequence_buttons_message() == "버튼 JSON 읽기 실패 · 시퀀스 버튼 목록 형식 오류");
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, json::parse(R"([{"steps": []}])"), ""});
    CHECK(model.sequence_buttons_message() == "버튼 JSON 읽기 실패 · 'name'");
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, false, nullptr, ""});
    CHECK(model.buttons.empty());
    CHECK(model.sequence_buttons_message().empty());
}

// (앱으로서 설명) 버튼 파일이 깨졌거나 아직 안 읽혔으면 버튼 추가를 거부한다(덮어써 날리지 않게).
TEST_CASE("add_button is refused while the button file is broken or not yet read") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    model.add_button();
    CHECK_FALSE(model.button_session.has_value());
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.front().title == "버튼 추가");
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, json(), "JSON 오류"});
    model.add_button();
    CHECK_FALSE(model.button_session.has_value());
    REQUIRE(model.popups.size() == 2);
    CHECK(model.popups.back().text == "저장된 버튼 JSON을 확인한 뒤 앱을 다시 열어 주세요.");
}

// (앱으로서 설명) 새 버튼은 SaveConfig 로 저장되고 ConfigSaved 를 받은 뒤 보인다.
TEST_CASE("a new button is saved through SaveConfig and appears after ConfigSaved") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::SaveConfig> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true,
                                  json::parse(R"([{"name": "기존", "steps": [{"keyboard": "a"}]}])"), ""});
    model.add_button();
    REQUIRE(model.button_session.has_value());
    CHECK(model.button_session->name == "시퀀스 2");
    CHECK(model.session_open());
    model.button_session->name = " 새 버튼 ";
    model.button_session->editor.add();
    model.save_button_edit();
    pump(bus, inbox, model);
    REQUIRE(saves.size() == 1);
    CHECK(saves.last().name == msg::ConfigName::SequenceButtons);
    CHECK(saves.last().data == json::parse(R"([{"name": "기존", "steps": [{"keyboard": "a"}]},
                                              {"name": "새 버튼", "steps": [{"goto": {"x": 960, "y": 540}}]}])"));
    CHECK(model.buttons.size() == 1);
    bus.publish(msg::ConfigSaved{msg::ConfigName::SequenceButtons, saves.last().request_id, true, ""});
    pump(bus, inbox, model);
    CHECK_FALSE(model.button_session.has_value());
    REQUIRE(model.buttons.size() == 2);
    CHECK(model.buttons[1].name == "새 버튼");
}

// (앱으로서 설명) 버튼 저장이 실패하면 편집 창을 열어 둔 채 오류를 보인다.
TEST_CASE("a failed button save keeps the edit window open and shows the error") {
    bus::Bus bus;
    Recorder<msg::SaveConfig> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, false, nullptr, ""});
    model.edit_button(0);
    model.button_session->name = "";
    model.save_button_edit();
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.back().title == "버튼 저장 오류");
    CHECK(model.popups.back().text == "버튼 이름을 입력하세요.");
    model.button_session->name = "x";
    model.button_session->editor.add();
    model.save_button_edit();
    bus.dispatch();
    REQUIRE(saves.size() == 1);
    model.apply(msg::ConfigSaved{msg::ConfigName::SequenceButtons, saves.last().request_id, false, "디스크 가득 참"});
    CHECK(model.button_session.has_value());
    CHECK(model.popups.back().text == "디스크 가득 참");
    CHECK(model.buttons.empty());
}

// (앱으로서 설명) 시퀀스 버튼을 누르면 그 단계들을 RunSequence 로 실행한다.
TEST_CASE("pressing a sequence button runs its steps") {
    bus::Bus bus;
    Recorder<msg::RunSequence> runs(bus);
    UiModel model = make_model(bus);
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true,
                                  json::parse(R"([{"name": "a", "steps": [{"keyboard": "a"}]}])"), ""});
    model.run_button(0);
    model.run_button(5);
    bus.dispatch();
    REQUIRE(runs.size() == 1);
    CHECK(runs.last().steps == json::parse(R"([{"keyboard": "a"}])"));
}

// (앱으로서 설명) 전투 숫자 칸은 세 대상의 값을 편집하고 저장한다.
TEST_CASE("battle number fields show and save all three targets") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::SaveBattleInputs> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::BattleInputsView{default_battle_inputs()});
    REQUIRE(model.battle_targets.size() == 3);
    CHECK(model.battle_targets[0].lead_px == "200");
    CHECK(model.retreat_gap_text == "250");
    model.battle_targets[1].lead_px = "300";
    model.battle_targets[1].pan_ms = "70";
    model.battle_targets[2].lead_px = "250";
    model.retreat_gap_text = "100";
    model.save_battle_numbers();
    pump(bus, inbox, model);
    REQUIRE(saves.size() == 1);
    CHECK(saves.last().data["targets"][1]["lead_px"] == 300);
    CHECK(saves.last().data["targets"][1]["pan_ms"] == 70);
    CHECK(saves.last().data["targets"][2]["lead_px"] == 250);
    CHECK(saves.last().data["retreat_gap_ms"] == 100);
    bus.publish(msg::CommandReply{saves.last().request_id, true, "", ""});
    pump(bus, inbox, model);
    CHECK(model.log_lines.back() == "12:00:00 전투 거리·시간 저장");
}

// (앱으로서 설명) 전투 숫자 저장이 검증에 실패하면 문구를 보이고 아무것도 보내지 않는다.
TEST_CASE("battle number save shows the validation message and sends nothing") {
    bus::Bus bus;
    Recorder<msg::SaveBattleInputs> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::BattleInputsView{default_battle_inputs()});
    model.battle_targets[0].lead_px = "5000";
    model.save_battle_numbers();
    model.battle_targets[0].lead_px = "x";
    model.save_battle_numbers();
    bus.dispatch();
    CHECK(saves.empty());
    REQUIRE(model.popups.size() == 2);
    CHECK(model.popups[0].title == "전투 설정 저장");
    CHECK(model.popups[0].text == "1번째 대상 조준 거리은 0~2200 사이 정수여야 합니다.");
    CHECK(model.popups[1].text == "invalid literal for int() with base 10: 'x'");
}

// (앱으로서 설명) 시작 시퀀스 편집기는 goto inward 를 받아들이고 설정 전체를 저장한다.
TEST_CASE("the start sequence editor accepts inward and saves the whole settings") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::SaveBattleInputs> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::BattleInputsView{default_battle_inputs()});
    model.open_battle_edit("시작", "/start");
    REQUIRE(model.battle_session.has_value());
    auto& editor = model.battle_session->editor;
    CHECK(editor.steps() == default_battle_inputs()["start"]);
    CHECK_NOTHROW(editor.checked());
    editor.command = "goto";
    editor.argument = "inward";
    editor.select(0);
    editor.command = "keyboard";
    editor.argument = "w";
    editor.add(true);
    model.save_battle_edit();
    pump(bus, inbox, model);
    REQUIRE(saves.size() == 1);
    CHECK(saves.last().data["start"][0] == json{{"keyboard", "w"}});
    CHECK(saves.last().data["targets"] == default_battle_inputs()["targets"]);
    bus.publish(msg::CommandReply{saves.last().request_id, true, "", ""});
    pump(bus, inbox, model);
    CHECK_FALSE(model.battle_session.has_value());
    CHECK(model.log_lines.back() == "12:00:00 전투 시퀀스 저장 · 시작");
}

// (앱으로서 설명) 공격 편집기는 조준·복귀와 결합한 실제 실행 형태로 검사한다.
TEST_CASE("the attack editor checks the attack joined with aim and return") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    model.apply(msg::BattleInputsView{default_battle_inputs()});
    model.open_battle_edit("1번째 대상 · 공격 시퀀스", "/targets/0/attack");
    REQUIRE(model.battle_session.has_value());
    CHECK(model.battle_session->attack_note);
    model.battle_session->editor.set_steps(json::parse(R"([{"wait": 10}])"));
    model.editor_validate(model.battle_session->editor);
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.back().title == "시퀀스 오류");
    CHECK(model.popups.back().text == "1번째 대상의 공격 입력을 추가하세요.");
    model.save_battle_edit();
    CHECK(model.popups.back().title == "전투 시퀀스 저장");
    CHECK(model.battle_session.has_value());
}

// (앱으로서 설명) 편집기 열기는 해석한 경로를 읽고 검사를 통과할 때만 단계를 바꾼다.
TEST_CASE("editor open reads the resolved path and replaces the steps only when they pass the check") {
    bus::Bus bus;
    Recorder<msg::ReadJsonFile> reads(bus);
    UiModel model = make_model(bus);
    CHECK(model.free_editor.path == "/seq/");
    model.editor_open(model.free_editor);
    bus.dispatch();
    CHECK(reads.empty());
    model.free_editor.path = "포만감";
    model.editor_open(model.free_editor);
    bus.dispatch();
    REQUIRE(reads.size() == 1);
    CHECK(reads.last().path == "/seq/포만감.json");
    model.apply(msg::JsonFileRead{reads.last().request_id, reads.last().path, true,
                                  json::parse(R"([{"goto": {"x": 1, "y": 1}}, {"click": 1}])"), ""});
    CHECK(model.free_editor.steps().empty());
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.back().title == "읽기 오류");
    model.free_editor.path = "/tmp/a.json";
    model.editor_open(model.free_editor);
    bus.dispatch();
    CHECK(reads.last().path == "/tmp/a.json");
    model.apply(msg::JsonFileRead{reads.last().request_id, reads.last().path, true,
                                  json::parse(R"([{"keyboard": "a"}])"), ""});
    CHECK(model.free_editor.steps() == json::parse(R"([{"keyboard": "a"}])"));
    model.apply(msg::JsonFileRead{reads.last().request_id, reads.last().path, true, json::array(), ""});
    CHECK(model.free_editor.steps().size() == 1);
}

// (앱으로서 설명) 편집기 저장은 먼저 검사하고 쓰기 실패를 알린다.
TEST_CASE("editor save checks first and reports write failures") {
    bus::Bus bus;
    Recorder<msg::WriteJsonFile> writes(bus);
    UiModel model = make_model(bus);
    model.free_editor.path = "out";
    model.editor_save(model.free_editor);
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.back().title == "저장 오류");
    model.free_editor.add();
    model.editor_save(model.free_editor);
    bus.dispatch();
    REQUIRE(writes.size() == 1);
    CHECK(writes.last().path == "/seq/out.json");
    CHECK(writes.last().data == json::parse(R"([{"goto": {"x": 960, "y": 540}}])"));
    model.apply(msg::JsonFileWritten{writes.last().request_id, writes.last().path, false, "권한 없음"});
    CHECK(model.popups.back().text == "권한 없음");
}

// (앱으로서 설명) 편집기 실행은 검사한 단계를 보내고 실행 오류를 보인다.
TEST_CASE("editor run sends the checked steps and shows run errors") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::RunSequence> runs(bus);
    UiModel model = make_model(bus);
    model.editor_run(model.free_editor);
    CHECK(model.popups.back().title == "실행 오류");
    model.free_editor.add();
    model.editor_run(model.free_editor);
    pump(bus, inbox, model);
    REQUIRE(runs.size() == 1);
    bus.publish(msg::CommandReply{runs.last().request_id, false, "자동 입력 중", ""});
    pump(bus, inbox, model);
    CHECK(model.popups.back().title == "실행 오류");
    CHECK(model.popups.back().text == "자동 입력 중");
}

// (앱으로서 설명) 편집기 검사 성공은 정보 팝업으로 알린다.
TEST_CASE("editor validate reports success as an information popup") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    model.free_editor.add();
    model.editor_validate(model.free_editor);
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.back().title == "검사");
    CHECK(model.popups.back().text == "시퀀스 형식이 올바릅니다.");
    CHECK_FALSE(model.popups.back().error);
}

namespace {

msg::InputSettingsView input_view() {
    msg::InputSettingsView view;
    view.settings = common::InputSettings::defaults().to_json();
    view.satiety = json::parse(R"([{"keyboard": "i"}, {"wait": 300}, {"keyboard": "i"}])");
    view.reconnect_paths = {"/cfg/게임실행_시퀀스_1.json", "/cfg/게임실행_시퀀스_2.json"};
    return view;
}

}  // namespace

// (앱으로서 설명) 화면에서 고친 우선순위는 '우선순위 저장' 때 설정 전체와 함께 보낸다.
TEST_CASE("saving input priorities sends the edited priorities with the whole settings") {
    bus::Bus bus;
    Recorder<msg::SaveInputSettings> saves(bus);
    UiModel model = make_model(bus);
    model.apply(input_view());
    model.input_priority_edits[common::InputKind::Satiety] = 6;

    model.save_input_priorities();
    bus.dispatch();

    REQUIRE(saves.size() == 1);
    CHECK(saves.last().data["priorities"]["satiety"] == 6);
    CHECK(saves.last().data["sequences"]["combat_setup"] == json::parse(R"([{"keyboard": "f"}])"));
    CHECK(saves.last().satiety.is_null());
}

// (앱으로서 설명) 포만감 파일이 바뀌어 설정이 다시 와도, 화면에서 고치던 우선순위는 지우지 않는다.
TEST_CASE("a new input settings view keeps unsaved priority edits") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    model.apply(input_view());
    model.input_priority_edits[common::InputKind::Manual] = 7;

    model.apply(input_view());

    CHECK(model.input_priority_edits[common::InputKind::Manual] == 7);
}

// (앱으로서 설명) 사냥 우클릭 편집기는 goto target 을 받아들이고, 저장이 성공하면 창을 닫는다.
TEST_CASE("the hunter click editor accepts target and closes after a successful save") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::SaveInputSettings> saves(bus);
    UiModel model = make_model(bus);
    model.apply(input_view());
    model.open_input_edit(common::InputKind::HunterClick);
    REQUIRE(model.input_session.has_value());
    auto& editor = model.input_session->editor;
    editor.select(1);
    editor.command = "wait";
    editor.argument = "120";
    editor.add(true);

    model.save_input_edit();
    pump(bus, inbox, model);
    REQUIRE(saves.size() == 1);
    bus.publish(msg::CommandReply{saves.last().request_id, true, "", ""});
    pump(bus, inbox, model);

    CHECK(saves.last().data["sequences"]["hunter_click"] ==
          json::parse(R"([{"goto": "target"}, {"wait": 120}, {"click": 1}])"));
    CHECK_FALSE(model.input_session.has_value());
    CHECK(model.log_lines.back() == "12:00:00 입력 시퀀스 저장 · 사냥 우클릭");
}

// (앱으로서 설명) 사냥 우클릭에서 goto target 을 지우면 저장하지 않고 이유를 보여 준다.
TEST_CASE("the hunter click editor refuses a sequence without the target goto") {
    bus::Bus bus;
    Recorder<msg::SaveInputSettings> saves(bus);
    UiModel model = make_model(bus);
    model.apply(input_view());
    model.open_input_edit(common::InputKind::HunterClick);
    model.input_session->editor.set_steps(json::parse(R"([{"click": 1}])"));

    model.save_input_edit();
    bus.dispatch();

    CHECK(saves.empty());
    REQUIRE_FALSE(model.popups.empty());
    CHECK(model.popups.back().text == "사냥 우클릭: goto \"target\" 이 하나 이상 있어야 합니다.");
    CHECK(model.input_session.has_value());
}

// (앱으로서 설명) 포만감 편집은 포만감 시퀀스를 따로 실어 보낸다(판단 계층이 포만감.json 에 저장).
TEST_CASE("the satiety editor sends the edited satiety sequence") {
    bus::Bus bus;
    Recorder<msg::SaveInputSettings> saves(bus);
    UiModel model = make_model(bus);
    model.apply(input_view());
    model.open_input_edit(common::InputKind::Satiety);
    REQUIRE(model.input_session.has_value());
    CHECK(model.input_session->editor.steps() == input_view().satiety);
    model.input_session->editor.set_steps(json::parse(R"([{"keyboard": "i"}, {"wait": 500}, {"keyboard": "i"}])"));

    model.save_input_edit();
    bus.dispatch();

    REQUIRE(saves.size() == 1);
    CHECK(saves.last().satiety == json::parse(R"([{"keyboard": "i"}, {"wait": 500}, {"keyboard": "i"}])"));
}

// (앱으로서 설명) 재접속 시퀀스 편집은 그 파일을 읽어 열고, 파일 저장이 확인되면 창을 닫는다.
TEST_CASE("the reconnect editor reads its file and closes after the file is written") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::ReadJsonFile> reads(bus);
    Recorder<msg::WriteJsonFile> writes(bus);
    UiModel model = make_model(bus);
    model.apply(input_view());

    model.open_input_edit(common::InputKind::Reconnect, 1);
    bus.dispatch();
    REQUIRE(reads.size() == 1);
    CHECK(reads.last().path == "/cfg/게임실행_시퀀스_2.json");
    bus.publish(msg::JsonFileRead{reads.last().request_id, reads.last().path, true,
                                  json::parse(R"([{"keyboard": "g"}])"), ""});
    pump(bus, inbox, model);
    REQUIRE(model.input_session.has_value());
    CHECK(model.input_session->editor.steps() == json::parse(R"([{"keyboard": "g"}])"));
    model.save_input_edit();
    pump(bus, inbox, model);
    REQUIRE(writes.size() == 1);
    bus.publish(msg::JsonFileWritten{writes.last().request_id, writes.last().path, true, ""});
    pump(bus, inbox, model);

    CHECK(writes.last().path == "/cfg/게임실행_시퀀스_2.json");
    CHECK_FALSE(model.input_session.has_value());
}

// (앱으로서 설명) 재접속 탭은 받은 설정으로 입력칸을 채우고, 고친 값을 숫자·목록으로 바꿔 저장 명령을 보낸다.
TEST_CASE("the reconnect tab fills its fields and saves the edited settings") {
    bus::Bus bus;
    Recorder<msg::SaveReconnectSettings> saves(bus);
    UiModel model = make_model(bus);
    common::ReconnectSettings received;
    received.enabled = true;
    received.interval_seconds = 3600;
    model.apply(msg::ReconnectSettingsView{received.to_json()});
    REQUIRE(model.reconnect_settings.has_value());
    CHECK(model.reconnect_interval_text == "3600");
    CHECK(model.reconnect_command_text == "/usr/bin/python3\n../게임실행_스크립트.py\n");
    model.reconnect_photo_delay_text = "2.5";
    model.reconnect_login_delay_text = " 3 ";
    model.reconnect_command_text = "python3\n  run.py \n\n";

    model.save_reconnect_settings();
    bus.dispatch();

    REQUIRE(saves.size() == 1);
    CHECK(saves.last().data["photo_delay_seconds"] == 2.5);
    CHECK(saves.last().data["login_delay_seconds"] == 3);
    CHECK(saves.last().data["command"] == json::array({"python3", "run.py"}));
    CHECK(saves.last().data["enabled"] == true);
}

// (앱으로서 설명) 숫자 칸이 숫자가 아니면 보내지 않고 이유를 보인다.
TEST_CASE("the reconnect tab refuses a non numeric delay") {
    bus::Bus bus;
    Recorder<msg::SaveReconnectSettings> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::ReconnectSettingsView{common::ReconnectSettings{}.to_json()});
    model.reconnect_photo_delay_text = "2초";

    model.save_reconnect_settings();
    bus.dispatch();

    CHECK(saves.empty());
    REQUIRE_FALSE(model.popups.empty());
    CHECK(model.popups.back().text == "사진 전 대기는 숫자여야 합니다.");
}

namespace {

json two_buttons() {
    return json::parse(R"([{"name": "거상", "steps": [{"keyboard": "a"}]}, {"name": "포만감", "steps": [{"keyboard": "b"}]}])");
}

}  // namespace

// (앱으로서 설명) 배정 파일이 없으면 휴대폰 탭은 시퀀스 목록 앞 5개를 보이고, 그렇다고 안내한다.
TEST_CASE("without a slot file the phone tab shows the first buttons and says so") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, two_buttons(), ""});
    model.apply(msg::ConfigLoaded{msg::ConfigName::MobileSlots, false, nullptr, ""});

    CHECK(model.mobile_slot_edits.names[0] == "거상");
    CHECK(model.mobile_slot_edits.names[1] == "포만감");
    CHECK(model.mobile_slot_edits.names[2].empty());
    CHECK(model.mobile_slot_of(1) == 2);
    CHECK(model.mobile_slots_text() == "아직 고른 적이 없어 시퀀스 목록 앞 5개가 차례로 보입니다.");
}

// (앱으로서 설명) 휴대폰 탭에서 고른 배정은 '저장' 때 SaveConfig(MobileSlots)로 가고, 성공 답이 오면 변경 표시가 사라진다.
TEST_CASE("phone slot choices are saved through SaveConfig") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::SaveConfig> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, two_buttons(), ""});
    model.apply(msg::ConfigLoaded{msg::ConfigName::MobileSlots, false, nullptr, ""});

    model.set_mobile_slot(0, "포만감");
    model.set_mobile_slot(1, "");
    CHECK(model.mobile_slots_dirty);
    model.save_mobile_slots();
    pump(bus, inbox, model);

    REQUIRE(saves.size() == 1);
    CHECK(saves.last().name == msg::ConfigName::MobileSlots);
    CHECK(saves.last().data == json::parse(R"({"slots": ["포만감", "", "", "", ""]})"));
    bus.publish(msg::ConfigSaved{msg::ConfigName::MobileSlots, saves.last().request_id, true, ""});
    bus.publish(msg::ConfigLoaded{msg::ConfigName::MobileSlots, true, saves.last().data, ""});
    pump(bus, inbox, model);
    CHECK_FALSE(model.mobile_slots_dirty);
    CHECK(model.mobile_slot_of(1) == 1);
    CHECK(model.mobile_slot_of(0) == 0);
}

// (앱으로서 설명) 시퀀스 목록에 없는 이름은 저장하지 않고 칸 번호와 함께 알린다.
TEST_CASE("a phone slot naming a missing button is not saved") {
    bus::Bus bus;
    Recorder<msg::SaveConfig> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, two_buttons(), ""});
    model.apply(msg::ConfigLoaded{msg::ConfigName::MobileSlots, true,
                                  json::parse(R"({"slots": ["", "", "지운 버튼", "", ""]})"), ""});

    model.save_mobile_slots();
    bus.dispatch();

    CHECK(saves.empty());
    REQUIRE(model.popups.size() == 1);
    CHECK(model.popups.back().text == "3번 칸의 '지운 버튼' 버튼이 시퀀스 목록에 없습니다.");
}

// (앱으로서 설명) 휴대폰에서 배정을 바꿔 새 배정이 오면, Pi 에서 고치던 선택은 덮어쓰지 않는다.
TEST_CASE("a slot change from the phone does not overwrite unsaved choices") {
    bus::Bus bus;
    UiModel model = make_model(bus);
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, two_buttons(), ""});
    model.apply(msg::ConfigLoaded{msg::ConfigName::MobileSlots, false, nullptr, ""});
    model.set_mobile_slot(4, "거상");

    model.apply(msg::ConfigLoaded{msg::ConfigName::MobileSlots, true,
                                  json::parse(R"({"slots": ["포만감", "", "", "", ""]})"), ""});

    CHECK(model.mobile_slot_edits.names[4] == "거상");
    model.revert_mobile_slots();
    CHECK(model.mobile_slot_edits.names[0] == "포만감");
    CHECK(model.mobile_slot_edits.names[4].empty());
}

// (앱으로서 설명) 다른 버튼과 같은 이름으로는 저장하지 않는다(휴대폰 배정이 이름으로 버튼을 찾기 때문).
TEST_CASE("a button cannot take the name of another button") {
    bus::Bus bus;
    Recorder<msg::SaveConfig> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, two_buttons(), ""});

    model.edit_button(1);
    model.button_session->name = "거상";
    model.save_button_edit();
    bus.dispatch();

    CHECK(saves.empty());
    CHECK(model.popups.back().text == "같은 이름의 버튼이 이미 있습니다: 거상");
}

// (앱으로서 설명) 휴대폰에 배정된 버튼의 이름을 바꾸면, 버튼 저장이 끝난 뒤 배정도 새 이름으로 옮겨 저장한다.
TEST_CASE("renaming an assigned button moves its phone slot to the new name") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    Recorder<msg::SaveConfig> saves(bus);
    UiModel model = make_model(bus);
    model.apply(msg::ConfigLoaded{msg::ConfigName::SequenceButtons, true, two_buttons(), ""});
    model.apply(msg::ConfigLoaded{msg::ConfigName::MobileSlots, true,
                                  json::parse(R"({"slots": ["", "포만감", "", "", ""]})"), ""});

    model.edit_button(1);
    model.button_session->name = "포만감 회복";
    model.save_button_edit();
    pump(bus, inbox, model);
    REQUIRE(saves.size() == 1);
    bus.publish(msg::ConfigSaved{msg::ConfigName::SequenceButtons, saves.last().request_id, true, ""});
    pump(bus, inbox, model);

    REQUIRE(saves.size() == 2);
    CHECK(saves.last().name == msg::ConfigName::MobileSlots);
    CHECK(saves.last().data == json::parse(R"({"slots": ["", "포만감 회복", "", "", ""]})"));
}

// (앱으로서 설명) 휴대폰 패널 상태는 그대로 받아 휴대폰 탭에 보인다.
TEST_CASE("the phone panel status is kept for the phone tab") {
    bus::Bus bus;
    ui::Inbox inbox(bus);
    UiModel model = make_model(bus);
    msg::MobilePanelStatus status;
    status.running = true;
    status.address = "https://pi.example.ts.net/";

    bus.publish(status);
    pump(bus, inbox, model);

    REQUIRE(model.mobile_status.has_value());
    CHECK(model.mobile_status->address == "https://pi.example.ts.net/");
}
