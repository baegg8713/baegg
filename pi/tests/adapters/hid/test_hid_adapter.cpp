// HidAdapter 의 버스 종단 테스트입니다(SimulatedTransport).
// legacy/tests/test_input_layers.py 의 NativeHidTests 시나리오를 버스 메시지로 옮겼다.
/*
 * [파일 개요] tests/adapters/hid/test_hid_adapter.cpp
 * (앱으로서 설명) HID adapter 는 앱의 출력 통로다. 판단 계층의 SubmitSequence 를 받아 블루투스 HID(키보드 + 절대좌표 마우스)로
 *   노트북에 입력하고 SequenceFinished 로 결과를 돌려준다. 클릭 전 커서 확인(CursorCheckRequest), busy 거부, 종료 시 취소도 여기 있다.
 * (개발지식을 위한 설명) 실제 BlueZ 대신 SimulatedTransport(HidOptions 의 simulate=true)를 넣는다. PI_HID_SIMULATE=1 과 같은 장치로,
 *   블루투스 없이도 실행 스레드·검증·결과 흐름은 운영과 똑같이 돈다(외부 경계만 바꾸는 테스트 대역).
 *   adapter 는 자기 스레드(서비스·실행)를 가지므로 pump() 로 결과가 올 때까지 기다린다.
 *   커서 확인 테스트는 화면 adapter 대신 테스트가 CursorCheckResult 를 직접 publish 한다.
 * (언어/문법 설명) using namespace std::chrono_literals 로 5000ms, 5ms 같은 시간 리터럴을 쓸 수 있다.
 */
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>

#include "adapters/hid/hid_adapter.hpp"
#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/hid.hpp"
#include "messages/storage.hpp"

using namespace pi;
using namespace std::chrono_literals;

namespace {

template <class Pred>
bool pump(bus::Bus& bus, Pred done, std::chrono::milliseconds limit = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    bus.dispatch();
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        bus.wait(5ms);
        bus.dispatch();
    }
    return true;
}

// (개발지식을 위한 설명) pump_for 는 조건 없이 정해진 시간 동안 버스를 돌린다. "아무 일도 일어나지 않아야 함"을 확인할 때 쓴다.
void pump_for(bus::Bus& bus, std::chrono::milliseconds duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) {
        bus.wait(5ms);
        bus.dispatch();
    }
}

struct Fixture {
    bus::Bus bus;
    bus::Recorder<msg::SequenceFinished> finished{bus};
    bus::Recorder<msg::HidStatus> status{bus};
    bus::Recorder<msg::CursorCheckRequest> checks{bus};
    bus::Recorder<msg::LogLine> logs{bus};
    adapters::HidAdapter adapter;

    // (언어/문법 설명) 생성자 초기화 목록(: adapter(...)): 멤버를 생성자 본문 전에 만든다. 참조·기본 생성자 없는 멤버는 이렇게만 만들 수 있다.
    explicit Fixture(bool verify_cursor = false)
        : adapter(bus, adapters::HidOptions{"hci0", "Pi5-ABS-HID", std::nullopt, true, verify_cursor}) {}

    void start() {
        bus.publish(msg::HidControl{msg::HidControl::Action::Start});
        REQUIRE(pump(bus, [&] { return !status.empty() && status.last().running; }));
    }

    void submit(std::int64_t id, const char* steps, bool jitter = false) {
        bus.publish(msg::SubmitSequence{id, msg::InputOwner::Manual, msg::Json::parse(steps), jitter});
    }

    const msg::SequenceFinished* result_for(std::int64_t id) const {
        for (const auto& item : finished.messages)
            if (item.id == id) return &item;
        return nullptr;
    }

    const msg::SequenceResult& wait_result(std::int64_t id, std::chrono::milliseconds limit = 5000ms) {
        REQUIRE(pump(bus, [&] { return result_for(id) != nullptr; }, limit));
        return result_for(id)->result;
    }
};

}  // namespace

// (앱으로서 설명) 키보드·마우스·문자열 입력 보고서가 순서대로, 고정된 HID 전용 CPU 한 곳에서 실행된다.
TEST_CASE("keyboard, mouse and text reports execute in order on one CPU") {
    Fixture f;
    f.start();
    const char* plan = R"([{"goto":{"x":960,"y":540}},{"wait":10},{"click":2},{"wait":10},
        {"keydown":"right"},{"wait":50},{"keyup":"right"},{"wait":10},
        {"keyboard_string":{"text":"한","layout":"ko_2set","interval_ms":20}}])";
    f.submit(1, plan);
    const auto& result = f.wait_result(1);
    REQUIRE(result.ok());
    CHECK(result.steps_completed == 9);
    REQUIRE(f.status.last().io_cpu.has_value());
    const int cpu = *f.status.last().io_cpu;
    CHECK(result.io_cpu == cpu);
    for (const auto& report : result.reports) CHECK(report.cpu == cpu);
    REQUIRE(result.reports.size() >= 5);
    const std::vector<std::pair<std::string, bool>> expected{
        {"absolute mouse", false}, {"absolute mouse", true}, {"absolute mouse", false},
        {"keyboard", true}, {"keyboard", false}};
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CHECK(result.reports[i].channel == expected[i].first);
        CHECK(result.reports[i].pressed == expected[i].second);
    }
    REQUIRE(result.waits.size() == 4);
    CHECK(result.waits[0]["actual_ms"] == 10.0);
    CHECK(result.waits[1]["actual_ms"] == 10.0);
    CHECK(result.waits[2]["actual_ms"] == 50.0);
    CHECK(result.waits[3]["actual_ms"] == 10.0);
    CHECK(f.result_for(1)->owner == msg::InputOwner::Manual);
}

// (앱으로서 설명) 대기 중 취소하면 눌린 입력을 떼고, 실행 중 새 제출은 busy 로 거부된다(줄 세우지 않음).
TEST_CASE("cancelling a wait releases held input and a submit while running is busy") {
    Fixture f;
    f.start();
    f.submit(1, R"([{"keydown":"shift"},{"wait":5000},{"keyup":"shift"}])");
    f.submit(2, R"([{"keyboard":"e"}])");
    const auto& busy = f.wait_result(2, 1000ms);
    CHECK(busy.status == msg::SequenceStatus::Busy);
    CHECK(busy.error == "another sequence is running");
    CHECK(busy.steps_total == 1);
    pump_for(f.bus, 100ms);
    CHECK(f.result_for(1) == nullptr);
    f.bus.publish(msg::CancelSequence{});
    const auto& result = f.wait_result(1, 1000ms);
    CHECK(result.status == msg::SequenceStatus::Cancelled);
    REQUIRE(result.reports.size() == 2);
    CHECK(result.reports[0].pressed);
    CHECK_FALSE(result.reports[1].pressed);
    CHECK(result.release_errors.empty());
    f.submit(3, R"([{"keyboard":"e"}])");
    CHECK(f.wait_result(3, 1000ms).ok());
    // 보고서 1(shift) + 해제 1 + e 누름·뗌 2
    REQUIRE(pump(f.bus, [&] { return f.status.last().detail.value("reports_sent", 0) == 4; }, 2000ms));
}

// (앱으로서 설명) 클릭·키 입력은 커서가 목표 위치에 갔는지 화면으로 확인한 뒤 보낸다.
TEST_CASE("click and key wait for the desktop cursor confirmation") {
    for (const char* action : {R"({"click":1})", R"({"keyboard":"e"})"}) {
        Fixture f(true);
        f.start();
        const std::string plan = std::string(R"([{"goto":{"x":100,"y":200}},{"wait":1},)") + action + "]";
        f.submit(5, plan.c_str());
        REQUIRE(pump(f.bus, [&] { return !f.checks.empty(); }, 2000ms));
        const auto request = f.checks.last();
        CHECK(request.sequence_id == 5);
        CHECK(request.step == 2);
        CHECK(request.target == msg::PointI{100, 200});
        pump_for(f.bus, 150ms);
        CHECK(f.result_for(5) == nullptr);
        CHECK(f.status.last().detail.value("reports_sent", 0) <= 1);
        f.bus.publish(msg::CursorCheckResult{5, 2, true, msg::PointI{100, 200}, ""});
        const auto& result = f.wait_result(5, 3000ms);
        REQUIRE(result.ok());
        CHECK(f.checks.size() == 1);
        CHECK(result.reports[1].channel == (action[2] == 'c' ? "absolute mouse" : "keyboard"));
        CHECK(result.reports[1].start_ms - result.reports[0].end_ms >= 150);
        CHECK(result.step_timings[2]["cursor_confirm_and_settle_ms"].get<double>() >= 39);
    }
}

// (앱으로서 설명) 커서를 확인하지 못하면 그 뒤의 누름을 보내지 않는다(엉뚱한 곳 클릭 방지).
TEST_CASE("notice photo move waits for the last configured goto even without a click") {
    for (bool confirmed : {false, true}) {
        Fixture f;
        f.start();
        const auto steps = msg::Json::parse(R"([{"goto":{"x":1200,"y":300}},{"wait":1}])");
        f.bus.publish(msg::SubmitSequence{15, msg::InputOwner::Manual, steps, false, true});
        REQUIRE(pump(f.bus, [&] { return !f.checks.empty(); }));
        const auto request = f.checks.last();
        CHECK(request.target == msg::PointI{1200, 300});
        CHECK(f.result_for(15) == nullptr);
        f.bus.publish(msg::CursorCheckResult{15, request.step, confirmed, std::nullopt, "fixture"});
        CHECK(f.wait_result(15).ok() == confirmed);
    }
}

TEST_CASE("an unconfirmed cursor never sends the dependent input") {
    Fixture f(true);
    f.start();
    f.submit(9, R"([{"goto":{"x":100,"y":200}},{"wait":1},{"keyboard":"e"}])", true);
    REQUIRE(pump(f.bus, [&] { return !f.checks.empty(); }, 2000ms));
    f.bus.publish(msg::CursorCheckResult{9, 2, false, std::nullopt, "observed cursor at (50,60)"});
    const auto& result = f.wait_result(9, 3000ms);
    CHECK(result.status == msg::SequenceStatus::CursorUnconfirmed);
    CHECK(result.error == "desktop cursor not confirmed at (100,200) · observed cursor at (50,60)");
    CHECK(result.failed_step == 2);
    REQUIRE(result.reports.size() == 1);
    CHECK(result.reports[0].channel == "absolute mouse");
    CHECK_FALSE(result.reports[0].pressed);
}

// (앱으로서 설명) 다른 질의의 늦은 답은 무시하고, 답이 없으면 시간 초과로 끝낸다.
TEST_CASE("a stale cursor answer is ignored and the check times out") {
    Fixture f(true);
    f.start();
    f.submit(11, R"([{"goto":{"x":100,"y":200}},{"wait":1},{"click":2}])");
    REQUIRE(pump(f.bus, [&] { return !f.checks.empty(); }, 2000ms));
    f.bus.publish(msg::CursorCheckResult{11, 1, true, std::nullopt, ""});
    f.bus.publish(msg::CursorCheckResult{10, 2, true, std::nullopt, ""});
    const auto& result = f.wait_result(11, 3000ms);
    CHECK(result.status == msg::SequenceStatus::CursorUnconfirmed);
    CHECK(result.error == "desktop cursor not confirmed at (100,200) · cursor check timed out");
    CHECK(result.reports.size() == 1);
}

// (앱으로서 설명) 커서 확인을 기다리는 중에 취소하면 누름을 보내지 않는다.
TEST_CASE("cancelling while waiting for the cursor sends no press") {
    Fixture f(true);
    f.start();
    f.submit(12, R"([{"goto":{"x":100,"y":200}},{"wait":1},{"click":2}])");
    REQUIRE(pump(f.bus, [&] { return !f.checks.empty(); }, 2000ms));
    f.bus.publish(msg::CancelSequence{});
    const auto& result = f.wait_result(12, 1000ms);
    CHECK(result.status == msg::SequenceStatus::Cancelled);
    CHECK(result.reports.size() == 1);
}

// (앱으로서 설명) 서비스(블루투스 연결)를 켜기 전의 제출은 한 번 실패로 답한다.
TEST_CASE("a submit before the service starts fails once") {
    Fixture f;
    f.submit(1, R"([{"keyboard":"e"}])");
    const auto& result = f.wait_result(1, 1000ms);
    CHECK(result.status == msg::SequenceStatus::Failed);
    CHECK(result.error == "HID 서비스가 실행 중이어야 합니다.");
    pump_for(f.bus, 50ms);
    CHECK(f.finished.size() == 1);
}

// (앱으로서 설명) 잘못된 시퀀스는 첫 입력을 보내기 전에 검증 문구와 함께 실패한다.
TEST_CASE("an invalid sequence fails with the validation message") {
    Fixture f;
    f.start();
    f.submit(2, R"([{"goto":{"x":30,"y":40}},{"click":1}])");
    const auto& result = f.wait_result(2, 1000ms);
    CHECK(result.status == msg::SequenceStatus::Failed);
    CHECK(result.error == "step 1: explicit wait required between HID actions");
    CHECK(result.steps_total == 2);
}

// (앱으로서 설명) 정지·시작 명령이 보고되는 서비스 상태(HidStatus.running)를 바꾼다.
TEST_CASE("stop and start toggle the reported service state") {
    Fixture f;
    f.start();
    CHECK(f.status.last().keyboard);
    CHECK(f.status.last().absolute_mouse);
    CHECK(f.status.last().adapter == "hci0");
    CHECK(f.status.last().detail.value("simulated", false));
    f.bus.publish(msg::HidControl{msg::HidControl::Action::Stop});
    REQUIRE(pump(f.bus, [&] { return !f.status.last().running; }, 2000ms));
    CHECK_FALSE(f.status.last().io_cpu.has_value());
    f.start();
    f.submit(4, R"([{"keyboard":"e"}])");
    CHECK(f.wait_result(4).ok());
    bool advertised = false;
    for (const auto& line : f.logs.messages)
        if (line.text == "BLE 광고 시작: 노트북에서 Pi5-ABS-HID를 페어링하세요.") advertised = true;
    CHECK(advertised);
}

// (앱으로서 설명) 상태는 주기적으로(0.5초) 다시 보낸다.
TEST_CASE("status is republished periodically") {
    Fixture f;
    f.start();
    const auto before = f.status.size();
    pump_for(f.bus, 1100ms);
    CHECK(f.status.size() >= before + 2);
}

// (앱으로서 설명) 앱 종료(Shutdown) 때 실행 중인 시퀀스를 취소하고 서비스를 멈춘다.
TEST_CASE("shutdown cancels the running sequence and stops the service") {
    Fixture f;
    f.start();
    f.submit(6, R"([{"keydown":"a"},{"wait":5000},{"keyup":"a"}])");
    pump_for(f.bus, 50ms);
    f.bus.publish(msg::Shutdown{});
    const auto& result = f.wait_result(6, 2000ms);
    CHECK(result.status == msg::SequenceStatus::Cancelled);
    REQUIRE(pump(f.bus, [&] { return !f.status.last().running; }, 2000ms));
    f.adapter.stop();
    f.submit(7, R"([{"keyboard":"e"}])");
    CHECK(f.wait_result(7, 1000ms).status == msg::SequenceStatus::Failed);
}
