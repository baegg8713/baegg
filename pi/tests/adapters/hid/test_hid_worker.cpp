// HidWorker 의 보고서 계약 테스트입니다(legacy/tests/test_hid_sequence.py 의 실행 부분).
// 보고서를 목록에 모으는 전송을 넣어 바이트·누름 시간·취소·실패 시 해제를 확인한다. 화면은 1920×1080 절대좌표다.
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

#include "adapters/hid/hid_worker.hpp"
#include "adapters/hid/transport.hpp"
#include "common/sequence.hpp"

using namespace pi;
using adapters::HidJob;
using adapters::HidWorker;

namespace {

struct RecordingTransport : adapters::Transport {
    std::mutex mutex;
    std::vector<adapters::Mouse> mice;
    std::vector<adapters::Keyboard> keyboards;
    std::function<bool(const adapters::Mouse&)> on_mouse;
    std::function<bool(const adapters::Keyboard&)> on_keyboard;

    bool keyboard(const adapters::Keyboard& report) override {
        {
            std::lock_guard lock(mutex);
            keyboards.push_back(report);
        }
        return on_keyboard ? on_keyboard(report) : true;
    }
    bool mouse(const adapters::Mouse& report) override {
        {
            std::lock_guard lock(mutex);
            mice.push_back(report);
        }
        return on_mouse ? on_mouse(report) : true;
    }
    adapters::Json status() override { return {{"running", true}}; }
};

struct Harness {
    RecordingTransport transport;
    std::mutex mutex;
    std::vector<std::promise<msg::SequenceFinished>> promises;
    std::size_t next = 0;
    std::unique_ptr<HidWorker> worker;

    Harness() {
        promises.resize(8);
        worker = std::make_unique<HidWorker>(
            transport, -1,
            [this](msg::SequenceFinished finished) {
                std::lock_guard lock(mutex);
                promises.at(next++).set_value(std::move(finished));
            },
            nullptr);
    }

    std::future<msg::SequenceFinished> submit(const char* json, bool jitter = true, std::uint64_t seed = 1,
                                              bool* accepted = nullptr) {
        std::future<msg::SequenceFinished> future;
        {
            std::lock_guard lock(mutex);
            future = promises.at(next).get_future();
        }
        HidJob job;
        job.id = 7;
        job.steps = common::validate_sequence(common::Json::parse(json));
        job.jitter = jitter;
        job.seed = seed;
        const bool ok = worker->submit(std::move(job));
        if (accepted) *accepted = ok;
        return future;
    }
};

msg::SequenceResult run(Harness& h, const char* json, bool jitter = true) {
    auto future = h.submit(json, jitter);
    REQUIRE(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    return future.get().result;
}

std::vector<bool> pressed_of(const msg::SequenceResult& result) {
    std::vector<bool> out;
    for (const auto& report : result.reports) out.push_back(report.pressed);
    return out;
}

}  // namespace

TEST_CASE("right click sends move, press and neutral release reports") {
    Harness h;
    const auto result = run(h, R"([{"goto":{"x":1919,"y":1079}},{"wait":80},{"click":1}])");
    REQUIRE(result.ok());
    REQUIRE(h.transport.mice.size() == 3);
    CHECK(h.transport.mice[0] == adapters::Mouse{0x00, 0xff, 0x7f, 0xff, 0x7f});
    CHECK(h.transport.mice[1][0] == 2);
    CHECK(h.transport.mice[2][0] == 0);
    const double actual = result.waits[0]["actual_ms"].get<double>();
    CHECK(actual >= 80.8);
    CHECK(actual <= 88);
    CHECK(pressed_of(result) == std::vector<bool>{false, true, false});
    for (const auto& report : result.reports) CHECK(report.accepted);
    // 누름 유지 120ms
    CHECK(result.reports[2].start_ms - result.reports[1].start_ms >= 120);
    CHECK(result.seed == 1);
}

TEST_CASE("battle waits use exact requested intervals without jitter") {
    Harness h;
    const auto result = run(h, R"([{"keydown":"esc"},{"wait":65},{"keyup":"esc"},{"wait":100},
                                   {"keydown":"esc"},{"wait":65},{"keyup":"esc"}])",
                            false);
    REQUIRE(result.ok());
    REQUIRE(result.waits.size() == 3);
    CHECK(result.waits[0]["actual_ms"] == 65.0);
    CHECK(result.waits[1]["actual_ms"] == 100.0);
    CHECK(result.waits[2]["actual_ms"] == 65.0);
    for (const auto& wait : result.waits) CHECK(wait["random_factor"] == 0.0);
    CHECK(result.seed == 0);
}

TEST_CASE("cancelling during a click releases the mouse") {
    Harness h;
    h.transport.on_mouse = [&](const adapters::Mouse& report) {
        if (report[0] == 2) h.worker->cancel();
        return true;
    };
    const auto result = run(h, R"([{"goto":{"x":10,"y":10}},{"wait":100},{"click":1}])");
    CHECK(result.status == msg::SequenceStatus::Cancelled);
    CHECK(result.error == "sequence cancelled");
    std::vector<int> buttons;
    for (const auto& report : h.transport.mice) buttons.push_back(report[0]);
    CHECK(buttons == std::vector<int>{0, 2, 0});
}

TEST_CASE("a cancel before submit does not carry over to the next sequence") {
    Harness h;
    h.worker->cancel();
    const auto result = run(h, R"([{"goto":{"x":30,"y":40}}])");
    CHECK(result.ok());
    CHECK(h.transport.mice.size() == 1);
}

TEST_CASE("a failed release report is retried only for the mouse") {
    Harness h;
    std::vector<int> attempts;
    h.transport.on_mouse = [&](const adapters::Mouse& report) {
        attempts.push_back(report[0]);
        return attempts.size() < 3 || attempts.size() == 4;
    };
    const auto result = run(h, R"([{"goto":{"x":30,"y":40}},{"wait":80},{"click":1}])");
    CHECK(attempts == std::vector<int>{0, 2, 0, 0});
    CHECK(result.status == msg::SequenceStatus::Failed);
    CHECK(result.failed_step == 2);
    std::vector<bool> accepted;
    for (const auto& report : result.reports) accepted.push_back(report.accepted);
    CHECK(accepted == std::vector<bool>{true, true, false, true});
    CHECK(result.release_errors.empty());
    CHECK(h.transport.keyboards.empty());
}

TEST_CASE("an unaccepted mouse report fails the sequence") {
    Harness h;
    h.transport.on_mouse = [](const adapters::Mouse&) { return false; };
    const auto result = run(h, R"([{"goto":{"x":30,"y":40}}])");
    CHECK_FALSE(result.ok());
    CHECK(result.error == "absolute mouse HID report not accepted by transport");
    CHECK(result.failed_step == 0);
}

TEST_CASE("a failed final release turns a completed sequence into a failure") {
    Harness h;
    int calls = 0;
    h.transport.on_keyboard = [&](const adapters::Keyboard&) { return ++calls == 1; };
    const auto result = run(h, R"([{"keydown":"shift"}])");
    CHECK(result.status == msg::SequenceStatus::Failed);
    CHECK(result.error == "HID release failed");
    CHECK(result.release_errors == std::vector<std::string>{"keyboard HID report not accepted by transport"});
    CHECK(result.steps_completed == 1);
    // 끝난 뒤 해제 보고서의 step 은 비어 있다(옛 결과의 null).
    CHECK_FALSE(result.reports.back().step.has_value());
}

TEST_CASE("keyboard combos are held for the pulse and released") {
    Harness h;
    const auto result = run(h, R"([{"keyboard":"ctrl+c"}])");
    REQUIRE(result.ok());
    REQUIRE(h.transport.keyboards.size() == 2);
    CHECK(h.transport.keyboards[0] == adapters::Keyboard{1, 0, 6, 0, 0, 0, 0, 0});
    CHECK(h.transport.keyboards[1] == adapters::Keyboard{});
    CHECK(result.reports[1].start_ms - result.reports[0].start_ms >= 100);
}

TEST_CASE("keyboard_string types shifted characters and waits only between characters") {
    Harness h;
    const auto result = run(h, R"([{"keyboard_string":{"text":"A!","interval_ms":20}}])", false);
    REQUIRE(result.ok());
    REQUIRE(h.transport.keyboards.size() == 4);
    CHECK(h.transport.keyboards[0] == adapters::Keyboard{2, 0, 4, 0, 0, 0, 0, 0});
    CHECK(h.transport.keyboards[2] == adapters::Keyboard{2, 0, 30, 0, 0, 0, 0, 0});
    REQUIRE(result.waits.size() == 1);
    CHECK(result.waits[0]["char"] == 0);
}

TEST_CASE("keyboard_string is refused while keys are held") {
    Harness h;
    const auto result = run(h, R"([{"keydown":"shift"},{"wait":1},{"keyboard_string":{"text":"a","interval_ms":1}}])");
    CHECK(result.status == msg::SequenceStatus::Failed);
    CHECK(result.error == "keyboard_string while keys held");
    CHECK(result.failed_step == 2);
    CHECK(h.transport.keyboards.back() == adapters::Keyboard{});
}

TEST_CASE("every report runs on the pinned CPU") {
    Harness h;
    const auto result = run(h, R"([{"goto":{"x":1,"y":1}},{"wait":5},{"keyboard":"e"}])");
    REQUIRE(result.ok());
    REQUIRE(result.io_cpu.has_value());
    CHECK(*result.io_cpu == h.worker->cpu());
    for (const auto& report : result.reports) CHECK(report.cpu == h.worker->cpu());
}

TEST_CASE("a second submit while running is refused") {
    Harness h;
    auto first = h.submit(R"([{"keydown":"shift"},{"wait":5000},{"keyup":"shift"}])");
    bool accepted = true;
    HidJob job;
    job.steps = common::validate_sequence(common::Json::parse(R"([{"keyboard":"e"}])"));
    accepted = h.worker->submit(std::move(job));
    CHECK_FALSE(accepted);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (;;) {
        {
            std::lock_guard lock(h.transport.mutex);
            if (!h.transport.keyboards.empty()) break;
        }
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    h.worker->cancel();
    REQUIRE(first.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    const auto result = first.get().result;
    CHECK(result.status == msg::SequenceStatus::Cancelled);
    CHECK(pressed_of(result) == std::vector<bool>{true, false});
}

TEST_CASE("destroying the worker cancels the running sequence and still reports it") {
    auto h = std::make_unique<Harness>();
    auto future = h->submit(R"([{"keydown":"a"},{"wait":5000},{"keyup":"a"}])");
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    h->worker.reset();
    REQUIRE(future.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    const auto result = future.get().result;
    CHECK(result.status == msg::SequenceStatus::Cancelled);
    CHECK(h->transport.keyboards.back() == adapters::Keyboard{});
}
