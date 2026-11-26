// FrameInterpreter 를 버스에만 붙여 FramePolicy·FrameReceived 를 넣고 FrameReading 을 확인한다.
// legacy/tests/test_input_layers.py 의 FrameInterpretation 시나리오를 포함한다.
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "bus/bus.hpp"
#include "interpret/vision/frame_interpreter.hpp"
#include "interpret/vision/minimap.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"

namespace msg = pi::msg;
namespace vision = pi::interpret::vision;
using pi::interpret::FrameInterpreter;

namespace {

// 조건이 참이 될 때까지 버스를 돌린다(작업 스레드가 publish 하면 wait 가 깨어난다). 5초 넘으면 실패.
bool pump_until(pi::bus::Bus& bus, const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bus.dispatch();
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        bus.wait(std::chrono::milliseconds(50));
        bus.dispatch();
    }
    return true;
}

msg::Bytes bytes(const std::string& text) { return msg::make_bytes(std::vector<std::uint8_t>(text.begin(), text.end())); }

std::string text_of(const msg::Bytes& data) { return data ? std::string(data->begin(), data->end()) : std::string(); }

msg::FramePolicy policy(std::uint64_t id, msg::ReadingMode mode, const std::string& stage = "battle") {
    msg::FramePolicy p;
    p.policy_id = id;
    p.key.stage = stage;
    p.rate = 10;
    p.mode = mode;
    return p;
}

msg::FrameReceived frame(std::uint64_t policy_id, std::uint64_t connection, msg::Bytes jpeg, double requested_at,
                         bool visible = true) {
    msg::FrameReceived f;
    f.policy_id = policy_id;
    f.connection = connection;
    f.jpeg = std::move(jpeg);
    f.game_visible = visible;
    f.detail = "수신";
    f.requested_at = requested_at;
    f.timing.frame_id = static_cast<std::int64_t>(requested_at);
    return f;
}

std::vector<std::uint8_t> encode(const cv::Mat& image) {
    std::vector<std::uint8_t> data;
    cv::imencode(".jpg", image, data, {cv::IMWRITE_JPEG_QUALITY, 95});
    return data;
}

// 12시 흰 사각형·아군 덩어리 + 상대 묶음(others) 프레임.
msg::Bytes opening_jpeg(const std::vector<int>& others) {
    cv::Mat image = cv::Mat::zeros(720, 1280, CV_8UC3);
    cv::Mat roi = image(cv::Range(vision::kCropY1, vision::kCropY2), cv::Range(vision::kCropX1, vision::kCameraX2));
    cv::rectangle(roi, {77, 15}, {139, 59}, cv::Scalar(200, 200, 200), 1);
    cv::rectangle(roi, {112, 31}, {124, 39}, cv::Scalar(31, 26, 22), -1);
    for (int d : others) {
        const cv::Point slot = vision::slot_center(d);
        cv::rectangle(roi, slot - cv::Point(4, 3), slot + cv::Point(4, 3), cv::Scalar(30, 70, 115), -1);
    }
    return msg::make_bytes(encode(image));
}

vision::FrameAnalysis fake(const std::string& detail) {
    vision::FrameAnalysis analysis;
    analysis.detail = detail;
    return analysis;
}

struct Harness {
    pi::bus::Bus bus;
    pi::bus::Recorder<msg::FrameReading> readings{bus};
    FrameInterpreter interpreter;
    Harness() : interpreter(bus) {}
    explicit Harness(FrameInterpreter::Analyzer analyzer) : interpreter(bus, std::move(analyzer)) {}

    // 분석된(analyzed=true) 판독 수가 count 가 될 때까지 기다린다.
    bool wait_analyzed(std::size_t count) {
        return pump_until(bus, [&] {
            std::size_t analyzed = 0;
            for (const auto& r : readings.messages) analyzed += r.analyzed;
            return analyzed >= count;
        });
    }
    const msg::FrameReading& last_analyzed() const {
        for (auto it = readings.messages.rbegin(); it != readings.messages.rend(); ++it) {
            if (it->analyzed) return *it;
        }
        throw std::runtime_error("no analyzed reading");
    }
};

}  // namespace

TEST_CASE("Initial pattern requires two consecutive matching results") {
    Harness h;
    h.bus.publish(policy(1, msg::ReadingMode::Pattern));
    const auto invalid = opening_jpeg({3, 6, 9});
    const auto valid = opening_jpeg({3, 6});
    int stamp = 0;
    for (const auto& [jpeg, confirmed] : std::vector<std::pair<msg::Bytes, bool>>{{invalid, false}, {valid, false}, {valid, true}}) {
        ++stamp;
        h.bus.publish(frame(1, 1, jpeg, stamp));
        REQUIRE(h.wait_analyzed(stamp));
        const auto& reading = h.last_analyzed();
        CHECK(reading.requested_at == stamp);
        CHECK(reading.pattern.has_value() == confirmed);
        if (!confirmed) CHECK(reading.detail.ends_with(" · 다음 프레임 확인"));
    }
    const auto& reading = h.last_analyzed();
    REQUIRE(reading.pattern.has_value());
    CHECK(reading.pattern->me == 12);
    CHECK(reading.pattern->others == std::vector<int>{3, 6});
    CHECK_FALSE(reading.pattern->exception);
    CHECK(reading.detail == "미니맵 판독 완료");
    CHECK(reading.direction == 12);
    CHECK(reading.camera.has_value());
}

TEST_CASE("Exception placement confirmed twice becomes an exception pattern without other groups") {
    Harness h;
    h.bus.publish(policy(1, msg::ReadingMode::Pattern));
    const auto invalid = opening_jpeg({3, 6, 9});
    h.bus.publish(frame(1, 1, invalid, 1));
    REQUIRE(h.wait_analyzed(1));
    CHECK_FALSE(h.last_analyzed().pattern.has_value());
    CHECK(h.last_analyzed().detail == "예외 패턴 · 아군 포함 4부대 감지 · 3부대 필요 · 다음 프레임 확인");
    h.bus.publish(frame(1, 1, invalid, 2));
    REQUIRE(h.wait_analyzed(2));
    const auto& reading = h.last_analyzed();
    REQUIRE(reading.pattern.has_value());
    CHECK(reading.pattern->exception);
    CHECK(reading.pattern->text == "예외 패턴 · 아군 포함 4부대 감지 · 3부대 필요");
    CHECK(reading.pattern->me == 12);
    CHECK(reading.pattern->others.empty());
    CHECK(reading.pattern->allies.empty());
    CHECK(reading.detail == "예외 패턴 · 아군 포함 4부대 감지 · 3부대 필요");
}

TEST_CASE("A policy change resets the two frame pattern confirmation") {
    Harness h;
    const auto valid = opening_jpeg({3, 6});
    h.bus.publish(policy(1, msg::ReadingMode::Pattern));
    h.bus.publish(frame(1, 1, valid, 1));
    REQUIRE(h.wait_analyzed(1));
    h.bus.publish(policy(2, msg::ReadingMode::Pattern, "other stage"));
    h.bus.publish(frame(2, 1, valid, 2));
    REQUIRE(h.wait_analyzed(2));
    CHECK_FALSE(h.last_analyzed().pattern.has_value());
    CHECK(h.last_analyzed().key.stage == "other stage");
    h.bus.publish(frame(2, 1, valid, 3));
    REQUIRE(h.wait_analyzed(3));
    CHECK(h.last_analyzed().pattern.has_value());
}

TEST_CASE("A frame without a pattern between two matching frames breaks the confirmation") {
    std::vector<std::string> details{"미니맵 판독 완료", "흰 박스가 없거나 여러 개임", "미니맵 판독 완료"};
    std::size_t call = 0;
    Harness h([&](const std::vector<std::uint8_t>&, msg::ReadingMode) {
        auto analysis = fake(details[call++]);
        if (analysis.detail == "미니맵 판독 완료") {
            analysis.pattern = msg::PatternReading{"10번", 12, {3, 6}, {{117, 31}}, false};
            analysis.direction = 12;
        }
        return analysis;
    });
    h.bus.publish(policy(1, msg::ReadingMode::Pattern));
    for (int stamp = 1; stamp <= 3; ++stamp) {
        h.bus.publish(frame(1, 1, bytes("f"), stamp));
        REQUIRE(h.wait_analyzed(stamp));
        CHECK_FALSE(h.last_analyzed().pattern.has_value());
    }
}

TEST_CASE("Latest pending frame replaces the previous one while analysis is busy") {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false, release = false;
    std::vector<std::string> analyzed;
    Harness h([&](const std::vector<std::uint8_t>& jpeg, msg::ReadingMode) {
        const std::string name(jpeg.begin(), jpeg.end());
        std::unique_lock lock(mutex);
        analyzed.push_back(name);
        if (name == "first") {
            entered = true;
            changed.notify_all();
            changed.wait_for(lock, std::chrono::seconds(3), [&] { return release; });
        }
        return fake("ready");
    });
    auto p = policy(1, msg::ReadingMode::Camera);
    p.recording = 123;
    h.bus.publish(p);
    h.bus.publish(frame(1, 1, bytes("first"), 1));
    h.bus.dispatch();
    {
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_for(lock, std::chrono::seconds(3), [&] { return entered; }));
    }
    h.bus.publish(frame(1, 1, bytes("second"), 2));
    h.bus.publish(frame(1, 1, bytes("third"), 3));
    h.bus.dispatch();
    {
        std::lock_guard lock(mutex);
        release = true;
    }
    changed.notify_all();
    REQUIRE(h.wait_analyzed(2));
    {
        std::lock_guard lock(mutex);
        CHECK(analyzed == std::vector<std::string>{"first", "third"});
    }
    std::vector<std::string> skipped, done;
    for (const auto& r : h.readings.messages) (r.analyzed ? done : skipped).push_back(text_of(r.jpeg));
    CHECK(skipped == std::vector<std::string>{"second"});
    CHECK(done == std::vector<std::string>{"first", "third"});
    for (const auto& r : h.readings.messages) {
        if (!r.analyzed) CHECK(r.detail == "수신");
    }
}

TEST_CASE("Frame from a previous request is not published") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode) { return fake("ready"); });
    h.bus.publish(policy(1, msg::ReadingMode::Pattern, "old"));
    h.bus.publish(policy(2, msg::ReadingMode::Camera, "new"));
    h.bus.publish(frame(1, 1, bytes("invalid JPEG"), 1));
    // 지금 조건의 프레임 하나를 뒤에 보내, 그 결과가 올 때까지 이전 조건의 프레임이 나오지 않았는지 본다.
    h.bus.publish(frame(2, 1, bytes("current"), 2));
    REQUIRE(h.wait_analyzed(1));
    REQUIRE(h.readings.size() == 1);
    CHECK(text_of(h.readings.last().jpeg) == "current");
    CHECK(h.readings.last().key.stage == "new");
    CHECK(h.readings.last().policy_id == 2);
}

TEST_CASE("Frames from an older connection or after a disconnect are dropped") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode) { return fake("ready"); });
    h.bus.publish(policy(1, msg::ReadingMode::Camera));
    h.bus.publish(frame(1, 2, bytes("new connection"), 1));
    REQUIRE(h.wait_analyzed(1));
    h.bus.publish(frame(1, 1, bytes("old connection"), 2));
    h.bus.publish(msg::FeedStatus{false, "노트북 연결 대기"});
    h.bus.publish(frame(1, 2, bytes("after disconnect"), 3));
    h.bus.publish(frame(1, 3, bytes("reconnected"), 4));
    REQUIRE(h.wait_analyzed(2));
    std::vector<std::string> seen;
    for (const auto& r : h.readings.messages) seen.push_back(text_of(r.jpeg));
    CHECK(seen == std::vector<std::string>{"new connection", "reconnected"});
    CHECK(h.readings.last().connection == 3);
}

TEST_CASE("Frames without a reading mode or game window are published without analysis") {
    int calls = 0;
    Harness h([&](const std::vector<std::uint8_t>&, msg::ReadingMode) {
        ++calls;
        return fake("ready");
    });
    h.bus.publish(policy(1, msg::ReadingMode::None));
    h.bus.publish(frame(1, 1, bytes("desktop"), 1));
    REQUIRE(h.wait_analyzed(1));
    CHECK(h.last_analyzed().detail == "수신");
    CHECK_FALSE(h.last_analyzed().camera.has_value());
    CHECK(text_of(h.last_analyzed().jpeg) == "desktop");

    h.bus.publish(policy(2, msg::ReadingMode::Camera));
    h.bus.publish(frame(2, 1, bytes("hidden"), 2, false));
    REQUIRE(h.wait_analyzed(2));
    h.bus.publish(frame(2, 1, nullptr, 3));
    REQUIRE(h.wait_analyzed(3));
    CHECK(h.last_analyzed().detail == "수신");
    CHECK(calls == 0);
}

TEST_CASE("Reason frames do not take the reading slot") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode) { return fake("ready"); });
    h.bus.publish(policy(1, msg::ReadingMode::Camera));
    auto reason = frame(1, 1, bytes("reason"), 1);
    reason.reason = true;
    h.bus.publish(reason);
    h.bus.publish(frame(1, 1, bytes("normal"), 2));
    REQUIRE(h.wait_analyzed(1));
    REQUIRE(h.readings.size() == 1);
    CHECK(text_of(h.readings.last().jpeg) == "normal");
}

TEST_CASE("Analysis errors become a detail message and the worker keeps running") {
    int call = 0;
    Harness h([&](const std::vector<std::uint8_t>&, msg::ReadingMode) -> vision::FrameAnalysis {
        if (call++ == 0) throw std::runtime_error("boom");
        return fake("ready");
    });
    h.bus.publish(policy(1, msg::ReadingMode::Camera));
    h.bus.publish(frame(1, 1, bytes("a"), 1));
    REQUIRE(h.wait_analyzed(1));
    CHECK(h.last_analyzed().detail == "미니맵 분석 실패 · boom");
    h.bus.publish(frame(1, 1, bytes("b"), 2));
    REQUIRE(h.wait_analyzed(2));
    CHECK(h.last_analyzed().detail == "ready");
}

TEST_CASE("Reading time comes from the latest tick and timing fields are kept") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode) { return fake("ready"); });
    h.bus.publish(msg::Tick{1000.5, 42.25, 1000500000000, 7});
    h.bus.publish(policy(1, msg::ReadingMode::Camera));
    auto f = frame(1, 1, bytes("a"), 41.5);
    f.timing.sequence = 99;
    f.timing.frame_request = "F";
    h.bus.publish(f);
    REQUIRE(h.wait_analyzed(1));
    const auto& r = h.last_analyzed();
    CHECK(r.timing.ready_at == 42.25);
    CHECK(r.timing.analyzed_wall_ns == 1000500000000);
    CHECK(r.timing.sequence == 99);
    CHECK(r.timing.frame_request == "F");
    CHECK(r.requested_at == 41.5);
}

TEST_CASE("Retreat mode publishes the overlay and its detail text from real JPEG analysis") {
    Harness h;
    h.bus.publish(policy(1, msg::ReadingMode::Retreat));
    h.bus.publish(frame(1, 1, msg::make_bytes(encode(cv::Mat::zeros(720, 1280, CV_8UC3))), 1));
    REQUIRE(h.wait_analyzed(1));
    CHECK(h.last_analyzed().retreat == msg::RetreatOverlay::NoOverlay);
    CHECK(h.last_analyzed().detail == "퇴각 메뉴·확인창 미검출");
    CHECK(h.last_analyzed().camera.has_value());
}

TEST_CASE("Stop finishes the pending frame and can be called twice") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode) { return fake("ready"); });
    h.bus.publish(policy(1, msg::ReadingMode::Camera));
    h.bus.publish(frame(1, 1, bytes("a"), 1));
    h.bus.dispatch();
    h.interpreter.stop();
    h.interpreter.stop();
    h.bus.dispatch();
    CHECK(h.readings.size() == 1);
}
