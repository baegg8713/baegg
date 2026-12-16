// 전투 정책 시나리오 테스트(legacy/tests/test_battle_camera.py BattlePolicyTests 를 옮긴 것).
// 엔진을 버스에 붙여 전투 상태·판독 프레임·거절 사건을 메시지로 넣고 SubmitSequence·CancelSequence·FramePolicy 를 본다.
/*
 * [파일 개요] tests/decide/test_battle_policy.cpp
 * (앱으로서 설명) 전투 정책: 전투 진입 후 16초 절대 제한, 부대 수가 맞지 않을 때의 퇴각(Esc), 퇴각 실패 재시도,
 *   전투 불가 공지(0x30DE) 뒤 18초 녹화, 거절 14 를 받으면 모든 자동 입력을 멈추는 안전장치를 시험한다.
 * (개발지식을 위한 설명) EngineFixture 를 상속한 PolicyFixture 로 "전투 중" 출발 상태를 만든다. 시간은 f.tick(초)로 흘리고
 *   경계값(115.99 → 116) 바로 앞뒤를 찍어 타이머가 정확히 언제 걸리는지 확인한다. 화면 판독 결과는 FrameReading 을
 *   직접 만들어 넣는다(실제 OpenCV 판독 없이).
 * (언어/문법 설명) struct PolicyFixture : EngineFixture 는 상속이다. 부모 생성자가 먼저 실행된 뒤 자식 생성자 본문이 실행된다.
 */
#include <catch2/catch_test_macros.hpp>

#include "engine_fixture.hpp"

using namespace pi;
using namespace pi::decide;
using namespace pi::decide::test;

namespace {

// PolicyFixture 는 Python BattlePolicyTests.setUp 과 같은 상태입니다:
// BLE 키보드만 연결, 캡처 중, steady 100초에 전투 진입(세션 1, 전투 번호 1).
struct PolicyFixture : EngineFixture {
    PolicyFixture() {
        hid(true, true, false);
        state.battle = true;
        state.battle_number = 1;
        state.battle_entered_mono = 100;
        state.battle_started_at = 1000;
        state.in_battle_cycle = true;
        publish_state();
    }

    // battle_submits 는 전투 판단이 낸 제출만 모읍니다(테스트가 직접 낸 수동 시퀀스는 뺀다).
    std::vector<json> battle_submits() const {
        std::vector<json> out;
        for (const auto& submit : submits.messages)
            if (submit.owner == msg::InputOwner::Battle) out.push_back(submit.steps);
        return out;
    }

    // frame 은 지금 요청 조건으로 판독한 프레임 하나를 보냅니다(Python frames.snapshot 의 latest).
    void frame(msg::FrameReading reading) {
        const auto& policy = engine.frame_policy();
        reading.policy_id = policy.policy_id;
        reading.key = policy.key;
        bus.publish(reading);
        bus.dispatch();
    }
};

}  // namespace

// (앱으로서 설명) 16초 제한은 전투 진입 패킷 시각부터 세고, 공격 입력이 대기 중이어도 취소하고 퇴각(Esc)을 먼저 보낸다.
TEST_CASE("sixteen second limit starts at battle entry and preempts even a pending attack") {
    PolicyFixture f;
    f.tick(100.1);
    BattleCamera* plan = f.engine.battle_camera();
    REQUIRE(plan);
    CHECK(plan->battle_deadline == 116);
    plan->last_progress = 112;
    plan->attack_pending = true;
    // Python: runtime.manual_future = plan.future = Future(). 같은 제출 하나가 수동 칸과 계획을 함께 차지하게 한다.
    REQUIRE(f.command(msg::RunSequence{0, json::array({json{{"keyboard", "e"}}})}).ok);
    const auto pending = f.submits.last().id;
    plan->input_submitted(pending);
    f.tick(115.99);
    CHECK(f.cancels.empty());
    f.tick(116);
    CHECK(f.cancels.size() == 1);
    CHECK(f.battle_submits().empty());
    f.finish(failed_result(), pending);
    f.tick(116.04);
    CHECK(f.battle_submits() == std::vector<json>{retreat_open()});
    CHECK_FALSE(plan->attack_pending);
}

TEST_CASE("three enemy groups are kept in the battle plan") {
    PolicyFixture f;
    f.tick(100.05);
    msg::FrameReading reading;
    reading.pattern = msg::PatternReading{"16번", 12, {3, 6, 9}, {P(117, 31)}, false};
    reading.camera = msg::CameraReading{P(117, 31), {}};
    reading.requested_at = 100.04;
    f.frame(reading);
    f.tick(100.1);
    REQUIRE(f.engine.battle_camera());
    REQUIRE(f.engine.battle_camera()->groups);
    CHECK(*f.engine.battle_camera()->groups == std::vector<int>{3, 9, 6});
    CHECK_FALSE(f.engine.battle_camera()->timeout_reason);
}

TEST_CASE("bad group count sends escape before starting the battle sequence") {
    // (개발지식을 위한 설명) 반복문 안에서 fixture 를 매번 새로 만들어 같은 시나리오를 입력만 바꿔 되풀이한다(간단한 표 테스트).
    for (const std::vector<int>& groups : {std::vector<int>{}, std::vector<int>{3}, std::vector<int>{3, 6, 9, 12}}) {
        PolicyFixture f;
        f.tick(100.05);
        msg::FrameReading reading;
        reading.pattern = msg::PatternReading{"확정된 예외 패턴", 12, groups, {}, true};
        reading.detail = "확정된 예외 패턴";
        reading.camera = msg::CameraReading{P(117, 31), {}};
        reading.requested_at = 100.04;
        reading.timing.frame_id = 1;
        reading.timing.sequence = 1;
        reading.timing.sender_ns = 1;
        reading.timing.received_at = 100.05;
        reading.timing.ready_at = 100.07;
        f.frame(reading);
        f.tick(100.1);
        CHECK(f.battle_submits() == std::vector<json>{retreat_open()});
        REQUIRE(f.engine.battle_camera());
        REQUIRE(f.engine.battle_camera()->timeout_reason);
        CHECK(f.engine.battle_camera()->timeout_reason->find("3부대 조건") != std::string::npos);
    }
}

// (앱으로서 설명) 앞선 퇴각이 실패했으면 16초가 되는 순간 한 번 더 퇴각한다.
TEST_CASE("an earlier retreat failure is retried when the absolute limit arrives") {
    PolicyFixture f;
    f.tick(101);
    BattleCamera* plan = f.engine.battle_camera();
    REQUIRE(plan);
    plan->finished = true;
    plan->retreat_stage = RetreatStage::Failed;
    f.tick(114.9);
    CHECK(f.battle_submits().empty());
    f.tick(116);
    CHECK(f.battle_submits() == std::vector<json>{retreat_open()});
    CHECK(plan->retreat_at_limit);
}

TEST_CASE("0x30DE reports the notice without starting a recording") {
    PolicyFixture f;
    f.bus.publish(msg::RejectionNoticeSeen{4, 0, 1000});
    f.tick(101);
    CHECK_FALSE(f.engine.frame_policy().recording);
    CHECK(f.logged("0x30DE [전투 거부(4,0)]"));
}

// (앱으로서 설명) 거절 14 처리가 실패해도 이전에 켜져 있던 자동 사냥을 복원한다.
TEST_CASE("rejection 14 pauses automation and restores it after processing") {
    PolicyFixture f;
    f.hid(true, true, true);
    f.engine.hunter().enabled = true;
    f.bus.publish(msg::RejectionNoticeSeen{4, 0, 1001});
    f.publish_state();
    CHECK(f.engine.hunter().enabled);
    f.bus.publish(msg::BattleRejected{14, 1001, 100});
    f.state.rejected = true;
    f.publish_state();
    CHECK(f.engine.rejection_paused());
    // 실행 중인 입력이 없으므로 취소 신호를 보내지 않는다(취소는 실행 중인 입력의 id 를 지정한다).
    CHECK(f.cancels.empty());
    CHECK_FALSE(f.engine.hunter().enabled);
    CHECK(f.reason_requests.empty());
    f.tick(100.999);
    CHECK(f.reason_requests.empty());
    f.tick(101);
    REQUIRE_FALSE(f.submits.empty());
    CHECK(f.submits.last().owner == msg::InputOwner::Trigger);
    CHECK(f.submits.last().steps ==
          json::array({json{{"goto", {{"x", 1400}, {"y", 200}}}}, json{{"wait", 100}}}));
    CHECK(f.reason_requests.empty());
    f.finish(ok_result());
    CHECK(f.reason_requests.size() == 1);
    CHECK(f.logged("1초 뒤 커서를 (1400, 200)으로 이동하고 사진과 공지 처리를 시작합니다."));
    CHECK(f.logged("사진 촬영 전 커서 위치 확인 완료 · 사진 요청"));
    const auto refused = f.command(msg::RunSequence{0, json::array({json{{"keyboard", "e"}}})});
    CHECK_FALSE(refused.ok);
    CHECK(refused.error == "게임에서 직접 확인한 뒤 자동 우클릭을 다시 켜세요.");
    f.bus.publish(msg::ReasonFrameProcessed{false, "테스트 실패"});
    f.bus.dispatch();
    CHECK_FALSE(f.engine.rejection_paused());
    CHECK(f.engine.hunter().enabled);
    CHECK(f.acknowledged.size() == 1);
    CHECK(f.logged("전투 거절 14 처리 실패 · 테스트 실패 · 자동 우클릭 재활성화"));
}

TEST_CASE("field login arms hunting before HID and mapping and respects an explicit stop") {
    EngineFixture f;
    msg::StateCause packet;
    packet.unix_s = 100;
    f.publish_state(packet);
    f.tick(100);
    REQUIRE(f.engine.hunter().enabled);
    CHECK(f.submits.empty());
    REQUIRE(f.command(msg::StopInputs{}).ok);
    f.hid(true, true, true);
    f.publish_state(packet);
    f.tick(101);
    CHECK_FALSE(f.engine.hunter().enabled);
    CHECK(f.submits.empty());
}

TEST_CASE("mobile manual mode owns input across battles until explicitly released") {
    EngineFixture f;
    using Action = msg::MobileCommand::Action;
    f.hid(true, true, true);
    f.engine.mapping().x_coeff = std::array<double,3>{1,0,0};
    f.engine.mapping().y_coeff = std::array<double,3>{0,1,0};
    auto sequence = json::array({json{{"keyboard","g"}}});
    REQUIRE_FALSE(f.command(msg::MobileCommand{0, Action::Sequence, sequence}).ok);
    REQUIRE(f.command(msg::MobileCommand{0, Action::Begin, {}}).ok);
    f.state.battle = true;
    f.state.battle_number = 1;
    f.state.battle_entered_mono = 10;
    f.publish_state();
    f.tick(30);
    CHECK(f.submits.empty());
    f.bus.publish(msg::BattleRejected{14, 30, 30});
    f.tick(32);
    CHECK_FALSE(f.engine.rejection_paused());
    CHECK(f.submits.empty());
    REQUIRE(f.command(msg::MobileCommand{0, Action::Sequence, sequence}).ok);
    CHECK(f.submits.last().steps == sequence);
    auto cancels_before_end = f.cancels.size();
    REQUIRE(f.command(msg::MobileCommand{0, Action::End, {}}).ok);
    CHECK(f.cancels.size() == cancels_before_end + 1);
    CHECK(f.engine.hunter().enabled);
    CHECK_FALSE(f.command(msg::MobileCommand{0, Action::Sequence, sequence}).ok);
}

TEST_CASE("field battle alarm requires fifty consecutive seconds outside battle wait") {
    EngineFixture f;
    bus::Recorder<msg::RejectionAlarm> alarms{f.bus};
    f.command(msg::SetVideoMode{0,"무시",0});
    f.engine.hunter().activate(10);
    f.tick(10);
    f.bus.publish(msg::MobileViewing{});
    f.tick(10.1);
    REQUIRE(f.engine.frame_policy().rate >= 20);
    f.tick(13);
    f.state.waiting_since = 13;
    f.publish_state();
    f.tick(18);
    CHECK(f.engine.frame_policy().rate == 0);
    REQUIRE(alarms.empty());
    f.tick(30);
    REQUIRE(alarms.empty());
    f.state.waiting_since.reset();
    f.publish_state();
    f.tick(30);
    f.tick(79.9);
    REQUIRE(alarms.empty());
    f.tick(80);
    REQUIRE(alarms.size() == 1);
    f.tick(90);
    CHECK(alarms.size() == 1);
}

TEST_CASE("one login sends Tab once and counts only its confirmed retreats") {
    EngineFixture f;
    bus::Recorder<msg::HuntingSessionEnded> summaries{f.bus};
    f.hid(true, true, true);
    msg::StateCause packet;
    packet.unix_s = 100;
    f.publish_state(packet);
    f.tick(100);
    // 접속하면 자동 사냥이 켜지며 초상화 기준을 잡기 전 포만감 시퀀스를 한 번 보낸다.
    REQUIRE(f.submits.size() == 1);
    CHECK(f.submits.last().steps == f.engine.hunter().satiety_sequence());
    f.finish(ok_result());
    for (int number = 1; number <= 2; ++number) {
        const double start = 100 + 10 * number;
        f.state.battle_number = number;
        f.state.battle_entered_mono = start;
        f.state.battle = true;
        f.publish_state();
        auto before = f.submits.size();
        f.tick(start);
        if (number == 1) {
            REQUIRE(f.submits.size() == before + 1);
            CHECK(f.submits.last().steps == json::array({json{{"keyboard", "tab"}}}));
            f.finish(ok_result());
        } else CHECK(f.submits.size() == before);
        auto* plan = f.engine.battle_camera();
        REQUIRE(plan);
        plan->finished = true;
        plan->retreat_stage = RetreatStage::Click;
        plan->retreat_input_ok = true;
        plan->timeout_reason = "퇴각 재시도";
        plan->completed_targets = number == 1;
        f.tick(start + 1);
        REQUIRE(plan->retreat_stage == RetreatStage::Confirm);
        f.finish(ok_result());
        f.state.battle = false;
        f.publish_state();
        f.tick(start + 2);
        msg::BattleEnded end{"test", {}, {}, start + 2, number};
        f.bus.publish(end);
        f.bus.publish(end);
        f.publish_state();
    }
    f.bus.publish(msg::Shutdown{});
    f.bus.dispatch();
    REQUIRE(summaries.size() == 1);
    CHECK(summaries.last().normal == 1);
    CHECK(summaries.last().abnormal == 1);
}

namespace {

void login_and_enter_battle(EngineFixture& f) {
    f.hid(true, true, true);
    msg::StateCause packet;
    packet.unix_s = 100;
    f.publish_state(packet);
    f.tick(100);
    f.finish(ok_result());
    f.state.battle_number = 1;
    f.state.battle_entered_mono = 110;
    f.state.battle = true;
    f.publish_state();
}

}  // namespace

// (앱으로서 설명) 접속 후 첫 전투에서 Tab 이 끝나고 0.3초가 지나기 전에는 패턴 판독을 요청하지 않는다.
TEST_CASE("login tab holds pattern reading until the tab finishes and settles") {
    EngineFixture f;
    login_and_enter_battle(f);
    f.tick(110);
    REQUIRE(f.submits.last().steps == json::array({json{{"keyboard", "tab"}}}));
    f.tick(110.1);
    CHECK(f.engine.frame_policy().mode == msg::ReadingMode::None);
    f.finish(ok_result());
    f.tick(110.2);
    CHECK(f.engine.frame_policy().mode == msg::ReadingMode::None);
    f.tick(110.6);
    CHECK(f.engine.frame_policy().mode == msg::ReadingMode::Pattern);
}

// (앱으로서 설명) 전투가 시작될 때 사냥 시퀀스가 실행 중이면 busy 로 기다리지 않고, 그것을 취소한 결과가 오자마자 Tab 을 보낸다.
TEST_CASE("login tab preempts a running hunter sequence at battle start") {
    EngineFixture f;
    f.hid(true, true, true);
    msg::StateCause packet;
    packet.unix_s = 100;
    f.publish_state(packet);
    f.tick(100);
    REQUIRE(f.submits.size() == 1);
    const auto feed = f.submits.last().id;
    f.state.battle_number = 1;
    f.state.battle_entered_mono = 110;
    f.state.battle = true;
    f.publish_state();
    f.tick(110);
    CHECK(f.submits.size() == 1);
    REQUIRE_FALSE(f.cancels.empty());
    CHECK(f.cancels.last().id == feed);
    f.finish(result(msg::SequenceStatus::Cancelled), feed);
    REQUIRE(f.submits.size() == 2);
    CHECK(f.submits.last().steps == json::array({json{{"keyboard", "tab"}}}));
    CHECK(f.submits.last().owner == msg::InputOwner::Battle);
}

// (앱으로서 설명) Tab 입력이 실패하면 같은 접속에서 Tab 을 다시 누른다.
TEST_CASE("failed login tab is sent again") {
    EngineFixture f;
    login_and_enter_battle(f);
    f.tick(110);
    REQUIRE(f.submits.last().steps == json::array({json{{"keyboard", "tab"}}}));
    const auto before = f.submits.size();
    f.finish(failed_result());
    f.tick(110.1);
    REQUIRE(f.submits.size() == before + 1);
    CHECK(f.submits.last().steps == json::array({json{{"keyboard", "tab"}}}));
}

TEST_CASE("local rejection test starts the photo workflow and emits a separate alarm") {
    EngineFixture f;
    bus::Recorder<msg::RejectionAlarm> alarms{f.bus};
    f.hid(true, true, true);
    f.tick(100);
    REQUIRE(f.command(msg::TestRejection14{}).ok);
    CHECK(alarms.size() == 1);
    CHECK(f.engine.rejection_paused());
    f.tick(101.1);
    REQUIRE(f.submits.size() == 1);
    f.finish(ok_result());
    CHECK(f.reason_requests.size() == 1);
    f.bus.publish(msg::RejectionNoticeSeen{3, 1, 101.2});
    f.publish_state();
    CHECK(alarms.size() == 2);
}

TEST_CASE("a dark notice 14 photo starts shuffle and waits for its result sequence") {
    EngineFixture f;
    f.hid(true, true, true);
    bus::Recorder<msg::ShuffleControl> controls{f.bus};
    f.bus.publish(msg::FeedStatus{true, "connected", 1});
    const auto steps = json::array({json{{"keyboard", "5"}}});
    f.engine.set_reconnect_reader([&](const std::string& path) {
        CHECK(path.ends_with("result3.json"));
        return steps;
    }, ".");
    f.tick(100);
    f.bus.publish(msg::BattleRejected{14, 100, 100});
    f.tick(101.1);
    f.finish(ok_result());
    f.bus.publish(msg::ReasonFrameProcessed{true, {}, true, 123});
    f.bus.dispatch();
    CHECK(f.engine.frame_policy().recording == 123);
    CHECK(f.engine.frame_policy().rate == 20);
    CHECK(f.engine.frame_policy().record_until_mono == 101.1 + 18);
    REQUIRE(controls.size() == 1);
    f.tick(101.2);
    REQUIRE(controls.size() == 1);
    CHECK(controls.last().start);
    CHECK(f.engine.rejection_paused());
    const auto before = f.submits.size();
    f.bus.publish(msg::BattleRejected{14, 101.3, 101.3});
    f.bus.publish(msg::ShuffleFinished{controls.last().round, 3, ""});
    f.tick(101.4);
    REQUIRE(f.submits.size() == before + 1);
    CHECK(f.submits.last().steps == steps);
    CHECK_FALSE(f.command(msg::RunSequence{0, steps}).ok);
    f.finish(ok_result());
    f.tick(102);
    CHECK_FALSE(f.engine.rejection_paused());
    CHECK(controls.size() == 1);
}

namespace {

// 재접속 설정을 읽은 것처럼 엔진에 넣는다(경로는 절대 경로라 기준 디렉터리와 상관없다).
void load_reconnect(EngineFixture& f, json settings) {
    f.bus.publish(msg::ConfigLoaded{msg::ConfigName::Reconnect, true, std::move(settings), ""});
    f.bus.dispatch();
}

json reconnect_json(double photo_delay = 0, double login_delay = 0) {
    return json{{"interval_seconds", 60},
                {"sequence_1", "/r/1.json"},
                {"sequence_2", "/r/2.json"},
                {"command", {"python3", "test.py"}},
                {"photo_delay_seconds", photo_delay},
                {"login_delay_seconds", login_delay}};
}

}  // namespace

TEST_CASE("reconnect waits for logout, fresh snapshot and script success before login input") {
    EngineFixture f;
    f.hid(true, true, true);
    f.engine.mapping().x_coeff = std::array<double, 3>{10, 0, 500};
    f.engine.mapping().y_coeff = std::array<double, 3>{0, 5, 400};
    auto step = json::array({json{{"keyboard", "g"}}});
    int first_reads = 0, second_reads = 0;
    f.engine.set_reconnect_reader(
        [&](const std::string& path) {
            ++(path == "/r/1.json" ? first_reads : second_reads);
            return step;
        },
        "/pi");
    load_reconnect(f, reconnect_json());
    bus::Recorder<msg::RequestReconnectFrame> photos{f.bus};
    bus::Recorder<msg::ProcessReconnectFrame> scripts{f.bus};
    f.tick(10);
    msg::StateCause cause;
    cause.unix_s = 100;
    f.publish_state(cause);
    f.tick(11);
    REQUIRE(f.engine.hunter().enabled);
    // 접속하면 자동 사냥이 켜지며 초상화 기준을 잡기 전 포만감 시퀀스를 한 번 보낸다.
    REQUIRE(f.submits.size() == 1);
    CHECK(f.submits.last().steps == f.engine.hunter().satiety_sequence());
    f.finish(ok_result());
    f.tick(12);
    CHECK(first_reads == 0);
    f.tick(72);
    REQUIRE(f.submits.size() == 2);
    CHECK(first_reads == 1);
    CHECK(photos.empty());
    f.finish(ok_result());
    f.tick(72.01);
    REQUIRE(photos.size() == 1);
    msg::FrameReceived frame;
    frame.reconnect = photos.last().id;
    frame.game_visible = true;
    frame.jpeg = msg::make_bytes({1, 2});
    f.bus.publish(frame);
    f.tick(73);
    REQUIRE(scripts.size() == 1);
    CHECK(scripts.last().command == std::vector<std::string>{"python3", "test.py"});
    CHECK(f.submits.size() == 2);
    CHECK(second_reads == 0);
    step = json::array({json{{"keyboard", "e"}}});
    SECTION("script failure stops before reading the next sequence") {
        f.bus.publish(msg::ReconnectScriptFinished{photos.last().id, false});
        f.tick(74);
        CHECK(second_reads == 0);
        CHECK(f.submits.size() == 2);
    }
    SECTION("script success loads the updated sequence") {
        f.bus.publish(msg::ReconnectScriptFinished{photos.last().id, true});
        f.tick(74);
        REQUIRE(f.submits.size() == 3);
        CHECK(second_reads == 1);
        CHECK(f.submits.last().steps == step);
    }
}

// (앱으로서 설명) 시퀀스 1 뒤 사진 전 대기, 스크립트 뒤 시퀀스 2 전 대기를 설정한 만큼 지킨다.
TEST_CASE("reconnect waits the configured delays before the photo and before sequence 2") {
    EngineFixture f;
    f.hid(true, true, true);
    f.engine.set_reconnect_reader([](const std::string&) { return json::array({json{{"keyboard", "g"}}}); }, "/pi");
    load_reconnect(f, reconnect_json(2, 3));
    bus::Recorder<msg::RequestReconnectFrame> photos{f.bus};
    f.tick(10);
    msg::StateCause cause;
    cause.unix_s = 100;
    f.publish_state(cause);
    f.tick(11);
    f.finish(ok_result());
    f.tick(12);
    f.tick(72);
    REQUIRE(f.submits.size() == 2);
    f.finish(ok_result());
    f.tick(73.9);
    CHECK(photos.empty());
    f.tick(74.1);
    REQUIRE(photos.size() == 1);
    msg::FrameReceived frame;
    frame.reconnect = photos.last().id;
    frame.game_visible = true;
    frame.jpeg = msg::make_bytes({1, 2});
    f.bus.publish(frame);
    f.tick(75);
    f.bus.publish(msg::ReconnectScriptFinished{photos.last().id, true});
    f.tick(77.9);
    CHECK(f.submits.size() == 2);
    f.tick(78.1);
    CHECK(f.submits.size() == 3);
}

// (앱으로서 설명) 재접속 설정을 저장하면 검사 뒤 파일로 저장하고, 상대 경로를 pi 디렉터리 기준으로 푼 경로를 입력 설정 탭에 알린다.
TEST_CASE("saving reconnect settings stores them and resolves relative sequence paths") {
    EngineFixture f;
    bus::Recorder<msg::InputSettingsView> inputs{f.bus};
    f.engine.set_reconnect_reader([](const std::string&) { return json::array(); }, "/home/pi/baegg/pi");
    json data = reconnect_json(1, 2);
    data["sequence_1"] = "../게임실행_시퀀스_1.json";

    const auto reply = f.command(msg::SaveReconnectSettings{0, data});

    REQUIRE(reply.ok);
    CHECK(f.engine.reconnect_settings().photo_delay_seconds == 1);
    REQUIRE_FALSE(f.saves.empty());
    CHECK(f.saves.last().name == msg::ConfigName::Reconnect);
    REQUIRE_FALSE(inputs.empty());
    CHECK(inputs.last().reconnect_paths ==
          std::vector<std::string>{"/home/pi/baegg/게임실행_시퀀스_1.json", "/r/2.json"});
}

// (앱으로서 설명) 대기 시간이 범위를 넘는 재접속 설정은 거절한다.
TEST_CASE("reconnect settings with an out of range delay are refused") {
    EngineFixture f;

    const auto reply = f.command(msg::SaveReconnectSettings{0, reconnect_json(601, 0)});

    CHECK_FALSE(reply.ok);
    CHECK(reply.error == "사진 전 대기는 0~600초 사이여야 합니다.");
    CHECK(f.saves.empty());
}

TEST_CASE("rejection 14 requests one reason photo per completed workflow") {
    PolicyFixture f;
    f.hid(true, true, true);
    f.bus.publish(msg::BattleRejected{14, 1001, 100.0});
    f.publish_state();
    f.bus.publish(msg::BattleRejected{14, 1001, 100.1});
    f.publish_state();
    f.tick(101.1);
    CHECK(f.reason_requests.empty());
    f.finish(ok_result());
    CHECK(f.reason_requests.size() == 1);
    CHECK(f.engine.rejection_paused());
    f.bus.publish(msg::ReasonFrameProcessed{false, "테스트 실패"});
    f.bus.dispatch();
    f.bus.publish(msg::BattleRejected{14, 1001, 102.0});
    f.publish_state();
    f.tick(103.0);
    CHECK(f.reason_requests.size() == 1);
    f.finish(ok_result());
    CHECK(f.reason_requests.size() == 2);
    // 다른 거절 코드는 사진도 정지도 요청하지 않는다.
    PolicyFixture other;
    other.bus.publish(msg::BattleRejected{3, 1001});
    other.publish_state();
    CHECK(other.reason_requests.empty());
    CHECK_FALSE(other.engine.rejection_paused());
}

namespace {

// unread_frame 은 거상 화면은 판독했지만 흰 사각형을 못 찾아 내 방향도 모르는 패턴 판독 프레임이다.
msg::FrameReading unread_frame(std::int64_t id, double requested_at) {
    msg::FrameReading reading;
    reading.detail = "흰 테두리 미검출";
    reading.camera = msg::CameraReading{std::nullopt, {}};
    reading.requested_at = requested_at;
    reading.timing.frame_id = id;
    return reading;
}

}  // namespace

// (앱으로서 설명) 전투 시작 미니맵을 계속 못 읽으면 Tab 을 한 번 누르고 다시 읽는다. 그래도 못 읽으면 퇴각한다.
TEST_CASE("an unreadable opening minimap presses Tab once and then retreats") {
    PolicyFixture f;
    f.tick(100);
    std::int64_t id = 0;
    double now = 100.05;
    // 1.5초 미만은 화면 전환 중일 수 있어 기다린다.
    for (; now < 101.5; now += .1) {
        f.frame(unread_frame(++id, now - .01));
        f.tick(now);
    }
    CHECK(f.battle_submits().empty());
    CHECK(f.submits.messages.empty());
    f.frame(unread_frame(++id, 101.6));
    f.tick(101.65);
    REQUIRE(f.submits.messages.size() == 1);
    CHECK(f.submits.last().steps == json::array({json{{"keyboard", "tab"}}}));
    CHECK(f.logged("미니맵 판독 실패 · Tab"));
    f.finish(ok_result());
    // Tab 적용(0.3초)을 기다린 뒤 다시 패턴을 읽는다. 다시 1.5초 동안 못 읽으면 퇴각한다(Tab 은 다시 누르지 않는다).
    now = 102;
    f.tick(now);
    REQUIRE(f.engine.frame_policy().mode == msg::ReadingMode::Pattern);
    for (; now < 103.7 && f.submits.messages.size() == 1; now += .1) {
        f.frame(unread_frame(++id, now - .01));
        f.tick(now);
    }
    REQUIRE(f.submits.messages.size() == 2);
    CHECK(f.submits.last().steps == retreat_open());
    CHECK(now > 103.4);
    REQUIRE(f.engine.battle_camera()->timeout_reason);
    CHECK(*f.engine.battle_camera()->timeout_reason == "미니맵 판독 실패 · Tab 후에도 판독 불가");
}

// (앱으로서 설명) 중간에 내 방향을 한 번이라도 읽으면 미니맵은 읽히는 것이라 Tab 을 누르지 않는다.
TEST_CASE("a readable minimap frame resets the unread timer") {
    PolicyFixture f;
    f.tick(100);
    std::int64_t id = 0;
    for (double now = 100.05; now < 102.5; now += .1) {
        auto reading = unread_frame(++id, now - .01);
        if (id == 10) reading.direction = 12;
        f.frame(reading);
        f.tick(now);
    }
    CHECK(f.submits.messages.empty());
}

// (앱으로서 설명) HP바 아래 몬스터 중심 거리(노트북 px)는 체력바를 읽는 Camera 판독 요청에 프레임 px 로 실린다.
TEST_CASE("the health bar center offset is sent with camera readings in frame pixels") {
    PolicyFixture f;
    auto data = default_battle_inputs();
    data["hp_offset_px"] = 150;
    f.bus.publish(msg::ConfigLoaded{msg::ConfigName::BattleInputs, true, data, ""});
    f.bus.dispatch();
    f.tick(100.05);
    CHECK(f.engine.frame_policy().mode == msg::ReadingMode::Pattern);
    CHECK(f.engine.frame_policy().hp_center_offset == 0);
    msg::FrameReading reading;
    reading.pattern = msg::PatternReading{"1번", 12, {3, 9}, {P(117, 31)}, false};
    reading.camera = msg::CameraReading{P(117, 31), {{12, {P(117, 31)}}, {3, {P(176, 61)}}, {9, {P(59, 61)}}}};
    reading.requested_at = 100.04;
    reading.timing.frame_id = 1;
    f.frame(reading);
    f.tick(100.1);
    // 요청 조건은 다음 주기에 배치 확정을 보고 바뀐다.
    f.tick(100.15);
    CHECK(f.engine.frame_policy().mode == msg::ReadingMode::Camera);
    CHECK(f.engine.frame_policy().hp_center_offset == 100);
}
