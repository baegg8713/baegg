// FrameInterpreter 를 버스에만 붙여 FramePolicy·FrameReceived 를 넣고 FrameReading 을 확인한다.
// legacy/tests/test_input_layers.py 의 FrameInterpretation 시나리오를 포함한다.
/*
 * [파일 개요] tests/interpret/vision/test_frame_interpreter.cpp
 * (앱으로서 설명) FrameInterpreter 는 화면 판독 계층이 버스에 붙는 클래스다. 판단 계층의 FramePolicy(무엇을 읽을지)와
 *   화면 adapter 의 FrameReceived(JPEG)를 받아, 자기 작업 스레드에서 OpenCV 판독을 하고 FrameReading 을 낸다.
 *   검사하는 규칙: 배치는 두 프레임 연속 같아야 확정, 대기 슬롯은 하나(최신 프레임으로 교체), 이전 policy_id·연결의 프레임은 버림,
 *   판독 예외는 문구로 바꾸고 스레드는 계속 동작, stop 은 두 번 불러도 안전.
 * (개발지식을 위한 설명) 작업 스레드가 있는 부품의 테스트라 결과가 비동기로 온다. pump_until 이 "조건이 참이 될 때까지
 *   bus.wait + dispatch" 를 반복하며 기다린다(sleep 으로 고정 시간 기다리지 않아 빠르고 덜 흔들린다).
 *   OpenCV 판독 함수를 람다(Analyzer)로 바꿔 끼워, 판독 결과·소요 시간을 테스트가 통제한다(의존성 주입).
 */
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <cmath>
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
// (언어/문법 설명) std::function<bool()> 은 "인자 없고 bool 을 돌려주는 호출 가능한 것"(람다 포함)을 담는 타입이다.
bool pump_until(pi::bus::Bus& bus, const std::function<bool()>& done) {
    // (언어/문법 설명) steady_clock 은 시스템 시각 변경에 영향받지 않는 단조 시계라 타임아웃 계산에 쓴다.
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

// (언어/문법 설명) msg::Bytes 는 shared_ptr 이라 bool 문맥에서 "가리키는 것이 있는가"로 쓰인다.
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

// (개발지식을 위한 설명) fake 는 진짜 OpenCV 판독 대신 정해진 결과를 돌려주는 가짜 판독 결과다(테스트 대역, stub).
vision::FrameAnalysis fake(const std::string& detail) {
    vision::FrameAnalysis analysis;
    analysis.detail = detail;
    return analysis;
}

/*
 * (개발지식을 위한 설명) Harness 는 Bus + FrameReading Recorder + FrameInterpreter 를 묶은 테스트 장치다.
 *   기본 생성자는 실제 OpenCV 판독을, Analyzer 를 받는 생성자는 가짜 판독을 쓴다.
 * (언어/문법 설명) explicit 은 한 인자 생성자가 암시적 변환에 쓰이지 않게 막는다. ": interpreter(bus)" 는 멤버 초기화 목록이다.
 */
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
        // (언어/문법 설명) rbegin·rend 는 역방향 반복자다. 뒤에서부터 찾아 가장 최근 것을 돌려준다.
        for (auto it = readings.messages.rbegin(); it != readings.messages.rend(); ++it) {
            if (it->analyzed) return *it;
        }
        throw std::runtime_error("no analyzed reading");
    }
};

}  // namespace

// (앱으로서 설명) 배치(Pattern)는 같은 조건·연결에서 두 프레임 연속 같은 결과일 때만 확정한다(한 장의 오판독으로 전투 계획을 세우지 않게).
TEST_CASE("Initial pattern requires two consecutive matching results") {
    Harness h;
    h.bus.publish(policy(1, msg::ReadingMode::Pattern));
    const auto invalid = opening_jpeg({3});
    const auto valid = opening_jpeg({3, 6});
    int stamp = 0;
    // (언어/문법 설명) 구조적 바인딩으로 pair 의 두 값을 jpeg·confirmed 로 받는다. 벡터 리터럴 자체가 입력 표 역할을 한다.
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

// (앱으로서 설명) 부대 수가 맞지 않는 예외 배치도 두 번 확인되면 "예외 패턴"으로 확정되어 판단 계층이 퇴각하게 한다.
TEST_CASE("Exception placement confirmed twice becomes an exception pattern without other groups") {
    Harness h;
    h.bus.publish(policy(1, msg::ReadingMode::Pattern));
    const auto invalid = opening_jpeg({3});
    h.bus.publish(frame(1, 1, invalid, 1));
    REQUIRE(h.wait_analyzed(1));
    CHECK_FALSE(h.last_analyzed().pattern.has_value());
    CHECK(h.last_analyzed().detail == "예외 패턴 · 아군 포함 2부대 감지 · 상대 2~3부대 필요 · 다음 프레임 확인");
    h.bus.publish(frame(1, 1, invalid, 2));
    REQUIRE(h.wait_analyzed(2));
    const auto& reading = h.last_analyzed();
    REQUIRE(reading.pattern.has_value());
    CHECK(reading.pattern->exception);
    CHECK(reading.pattern->text == "예외 패턴 · 아군 포함 2부대 감지 · 상대 2~3부대 필요");
    CHECK(reading.pattern->me == 12);
    CHECK(reading.pattern->others.empty());
    CHECK(reading.pattern->allies.empty());
    CHECK(reading.detail == "예외 패턴 · 아군 포함 2부대 감지 · 상대 2~3부대 필요");
}

// (앱으로서 설명) 요청 조건(policy_id)이 바뀌면 이전 조건에서 본 첫 프레임은 연속 확인에 쓰지 않는다.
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

// (앱으로서 설명) 두 번의 "같은 결과" 사이에 판독 실패 프레임이 끼면 연속이 끊긴다.
TEST_CASE("A frame without a pattern between two matching frames breaks the confirmation") {
    std::vector<std::string> details{"미니맵 판독 완료", "흰 박스가 없거나 여러 개임", "미니맵 판독 완료"};
    std::size_t call = 0;
    // (언어/문법 설명) Analyzer 람다의 매개변수 이름을 생략하면 그 인자를 쓰지 않는다는 뜻이다.
    Harness h([&](const std::vector<std::uint8_t>&, msg::ReadingMode, double) {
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

// (앱으로서 설명) 판독이 바쁜 동안 들어온 프레임은 대기 슬롯 하나에서 최신 것으로 교체되고, 밀린 것은 analyzed=false 로 바로 나간다.
// (개발지식을 위한 설명) mutex + condition_variable 로 첫 판독을 일부러 붙잡아 두어 "바쁜 상태"를 결정적으로 재현한다.
TEST_CASE("Latest pending frame replaces the previous one while analysis is busy") {
    std::mutex mutex;
    std::condition_variable changed;
    bool entered = false, release = false;
    std::vector<std::string> analyzed;
    Harness h([&](const std::vector<std::uint8_t>& jpeg, msg::ReadingMode, double) {
        const std::string name(jpeg.begin(), jpeg.end());
        // (언어/문법 설명) std::unique_lock 은 condition_variable::wait 와 함께 쓰는 잠금(기다리는 동안 잠금을 풀었다가 깨면 다시 잡는다).
        std::unique_lock lock(mutex);
        analyzed.push_back(name);
        if (name == "first") {
            entered = true;
            changed.notify_all();
            // (언어/문법 설명) wait_for(잠금, 시간, 조건) 은 조건이 참이 되거나 시간이 지날 때까지 잔다. 조건 람다로 가짜 깨어남을 처리한다.
            changed.wait_for(lock, std::chrono::seconds(3), [&] { return release; });
        }
        return fake("ready");
    });
    auto p = policy(1, msg::ReadingMode::Camera);
    p.recording = 123;
    h.bus.publish(p);
    h.bus.publish(frame(1, 1, bytes("first"), 1));
    h.bus.dispatch();
    // (언어/문법 설명) { } 블록으로 잠금의 수명을 짧게 한다. 블록을 나가면 소멸자가 잠금을 푼다(RAII).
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
    // (언어/문법 설명) 조건 연산자로 두 벡터 중 하나를 고른 뒤 바로 push_back 한다(둘 다 같은 타입의 lvalue 라 가능).
    for (const auto& r : h.readings.messages) (r.analyzed ? done : skipped).push_back(text_of(r.jpeg));
    CHECK(skipped == std::vector<std::string>{"second"});
    CHECK(done == std::vector<std::string>{"first", "third"});
    for (const auto& r : h.readings.messages) {
        if (!r.analyzed) CHECK(r.detail == "수신");
    }
}

// (앱으로서 설명) policy_id 가 지난 프레임은 판독도 발행도 하지 않는다(늦게 도착한 옛 조건 결과로 판단하지 않게).
TEST_CASE("Frame from a previous request is not published") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode, double) { return fake("ready"); });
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

// (앱으로서 설명) 화면 연결 번호(connection)가 바뀌거나 끊긴 뒤에 온 이전 연결의 프레임은 버린다.
TEST_CASE("Frames from an older connection or after a disconnect are dropped") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode, double) { return fake("ready"); });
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

// (앱으로서 설명) 판독 종류가 None 이거나 게임 창이 안 보이거나 JPEG 가 없으면 OpenCV 를 부르지 않고 수신 정보만 낸다.
TEST_CASE("Frames without a reading mode or game window are published without analysis") {
    int calls = 0;
    Harness h([&](const std::vector<std::uint8_t>&, msg::ReadingMode, double) {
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

// (앱으로서 설명) 거절 14 사진(reason 프레임)은 저장용이라 판독 슬롯을 차지하지 않는다.
TEST_CASE("Reason frames do not take the reading slot") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode, double) { return fake("ready"); });
    h.bus.publish(policy(1, msg::ReadingMode::Camera));
    auto reason = frame(1, 1, bytes("reason"), 1);
    reason.reason = true;
    h.bus.publish(reason);
    h.bus.publish(frame(1, 1, bytes("normal"), 2));
    REQUIRE(h.wait_analyzed(1));
    REQUIRE(h.readings.size() == 1);
    CHECK(text_of(h.readings.last().jpeg) == "normal");
}

// (앱으로서 설명) 판독 함수가 예외를 던져도 작업 스레드가 죽지 않고 "미니맵 분석 실패 · 이유" 문구로 바꿔 낸다.
TEST_CASE("Analysis errors become a detail message and the worker keeps running") {
    int call = 0;
    // (언어/문법 설명) -> vision::FrameAnalysis 는 람다의 반환 타입을 명시한다. throw 와 return 이 섞여 추론이 애매할 때 쓴다.
    Harness h([&](const std::vector<std::uint8_t>&, msg::ReadingMode, double) -> vision::FrameAnalysis {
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

// (앱으로서 설명) 판독 끝 시각은 실제 시계가 아니라 마지막 Tick 의 시각으로 채운다(계층은 Tick 시각만 쓴다는 규칙).
TEST_CASE("Reading time comes from the latest tick and timing fields are kept") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode, double) { return fake("ready"); });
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

// (앱으로서 설명) 가짜가 아닌 실제 OpenCV 판독 경로로 퇴각 모드가 동작하는지 끝까지 확인한다.
TEST_CASE("Retreat mode publishes the overlay and its detail text from real JPEG analysis") {
    Harness h;
    h.bus.publish(policy(1, msg::ReadingMode::Retreat));
    h.bus.publish(frame(1, 1, msg::make_bytes(encode(cv::Mat::zeros(720, 1280, CV_8UC3))), 1));
    REQUIRE(h.wait_analyzed(1));
    CHECK(h.last_analyzed().retreat == msg::RetreatOverlay::NoOverlay);
    CHECK(h.last_analyzed().detail == "퇴각 메뉴·확인창 미검출");
    CHECK(h.last_analyzed().camera.has_value());
}

// (앱으로서 설명) 종료 때 stop 은 대기 중 프레임을 마무리하고, 두 번 불러도 안전해야 한다(종료 경로가 여러 곳이라).
TEST_CASE("Stop finishes the pending frame and can be called twice") {
    Harness h([](const std::vector<std::uint8_t>&, msg::ReadingMode, double) { return fake("ready"); });
    h.bus.publish(policy(1, msg::ReadingMode::Camera));
    h.bus.publish(frame(1, 1, bytes("a"), 1));
    h.bus.dispatch();
    h.interpreter.stop();
    h.interpreter.stop();
    h.bus.dispatch();
    CHECK(h.readings.size() == 1);
}

namespace {

// 무늬 배경을 (dx, dy) 만큼 옮긴 1280×720 JPEG 입니다(카메라가 -dx, -dy 로 움직인 화면).
msg::Bytes shifted_background(double dx, double dy) {
    cv::Mat noise(720, 1280, CV_8UC3);
    cv::RNG rng(21);
    rng.fill(noise, cv::RNG::UNIFORM, cv::Scalar(30, 60, 70), cv::Scalar(70, 120, 120));
    cv::GaussianBlur(noise, noise, cv::Size(0, 0), 3);
    cv::Mat moved;
    const cv::Mat shift = (cv::Mat_<double>(2, 3) << 1, 0, dx, 0, 1, dy);
    cv::warpAffine(noise, moved, shift, noise.size(), cv::INTER_LINEAR, cv::BORDER_REFLECT);
    return msg::make_bytes(encode(moved));
}

}  // namespace

// (앱으로서 설명) 색상 식별 모드의 Camera 판독은 연속 프레임의 배경 이동량을 이어 더해 카메라 이동 누적을 싣는다.
TEST_CASE("Color camera reading accumulates the camera motion between analyzed frames") {
    Harness h;
    auto p = policy(1, msg::ReadingMode::Camera);
    p.color = msg::ColorDetectParams{};
    h.bus.publish(p);
    // 배경이 왼쪽으로 20px 씩 가면 카메라는 오른쪽으로 20px 씩 간다.
    const double shifts[] = {0, -20, -40};
    for (int i = 0; i < 3; ++i) {
        h.bus.publish(frame(1, 1, shifted_background(shifts[i], 0), i + 1));
        REQUIRE(h.wait_analyzed(static_cast<std::size_t>(i + 1)));
    }
    const auto& reading = h.last_analyzed();
    REQUIRE(reading.motion);
    CHECK(reading.motion->measured);
    CHECK(reading.motion->offset.x > 38);
    CHECK(reading.motion->offset.x < 42);
    CHECK(std::abs(reading.motion->offset.y) < 2);
    CHECK(reading.color.has_value());
    CHECK_FALSE(reading.scene.has_value());
    const std::uint64_t epoch = reading.motion->epoch;
    // 같은 전투에서 판독 조건만 바뀌면(Pattern → Camera 등) 누적을 이어 간다.
    auto next = policy(2, msg::ReadingMode::Camera);
    next.color = msg::ColorDetectParams{};
    h.bus.publish(next);
    h.bus.publish(frame(2, 1, shifted_background(-60, 0), 4));
    REQUIRE(h.wait_analyzed(4));
    REQUIRE(h.last_analyzed().motion);
    CHECK(h.last_analyzed().motion->epoch == epoch);
    CHECK(h.last_analyzed().motion->offset.x > 58);
    // 다른 전투면 0 에서 새 epoch 로 다시 센다.
    auto other = policy(3, msg::ReadingMode::Camera);
    other.key.battle_number = 2;
    other.color = msg::ColorDetectParams{};
    h.bus.publish(other);
    h.bus.publish(frame(3, 1, shifted_background(-60, 0), 5));
    REQUIRE(h.wait_analyzed(5));
    REQUIRE(h.last_analyzed().motion);
    CHECK(h.last_analyzed().motion->epoch == epoch + 1);
    CHECK(h.last_analyzed().motion->offset == msg::PointF{0, 0});
}

// (앱으로서 설명) 이펙트로 한 장을 못 재도 누적은 끊기지 않고, 다음 장을 마지막으로 잰 프레임과 비교해 이어 간다.
TEST_CASE("Color camera reading skips one unmeasurable frame without breaking the motion sum") {
    Harness h;
    auto p = policy(1, msg::ReadingMode::Camera);
    p.color = msg::ColorDetectParams{};
    h.bus.publish(p);
    h.bus.publish(frame(1, 1, shifted_background(0, 0), 1));
    REQUIRE(h.wait_analyzed(1));
    const std::uint64_t epoch = h.last_analyzed().motion->epoch;
    // 화면 전체가 다른 무늬(스킬 이펙트로 가려진 것과 같은 상황).
    cv::Mat flash(720, 1280, CV_8UC3);
    cv::RNG rng(99);
    rng.fill(flash, cv::RNG::UNIFORM, cv::Scalar(0, 0, 0), cv::Scalar(255, 255, 255));
    h.bus.publish(frame(1, 1, msg::make_bytes(encode(flash)), 1.1));
    REQUIRE(h.wait_analyzed(2));
    REQUIRE(h.last_analyzed().motion);
    CHECK_FALSE(h.last_analyzed().motion->current);
    CHECK(h.last_analyzed().motion->epoch == epoch);
    h.bus.publish(frame(1, 1, shifted_background(-40, 0), 1.2));
    REQUIRE(h.wait_analyzed(3));
    const auto motion = *h.last_analyzed().motion;
    CHECK(motion.current);
    CHECK(motion.epoch == epoch);
    CHECK(motion.offset.x > 38);
    CHECK(motion.offset.x < 42);
}
