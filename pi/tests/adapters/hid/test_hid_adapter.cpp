// HidAdapter 의 버스 종단 테스트입니다(SimulatedTransport).
// legacy/tests/test_input_layers.py 의 NativeHidTests 시나리오를 버스 메시지로 옮겼다.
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

TEST_CASE("a submit before the service starts fails once") {
    Fixture f;
    f.submit(1, R"([{"keyboard":"e"}])");
    const auto& result = f.wait_result(1, 1000ms);
    CHECK(result.status == msg::SequenceStatus::Failed);
    CHECK(result.error == "HID 서비스가 실행 중이어야 합니다.");
    pump_for(f.bus, 50ms);
    CHECK(f.finished.size() == 1);
}

TEST_CASE("an invalid sequence fails with the validation message") {
    Fixture f;
    f.start();
    f.submit(2, R"([{"goto":{"x":30,"y":40}},{"click":1}])");
    const auto& result = f.wait_result(2, 1000ms);
    CHECK(result.status == msg::SequenceStatus::Failed);
    CHECK(result.error == "step 1: explicit wait required between HID actions");
    CHECK(result.steps_total == 2);
}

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

TEST_CASE("status is republished periodically") {
    Fixture f;
    f.start();
    const auto before = f.status.size();
    pump_for(f.bus, 1100ms);
    CHECK(f.status.size() >= before + 2);
}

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
