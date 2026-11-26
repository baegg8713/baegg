// 화면 adapter 버스 종단 테스트: 루프백 소켓으로 가짜 노트북 송신기를 만들어 와이어 바이트와 발행 메시지를 확인한다.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "adapters/screen/screen_adapter.hpp"
#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/frame.hpp"
#include "messages/storage.hpp"

using namespace pi;
using Bytes = std::vector<std::uint8_t>;

namespace {

constexpr std::uint64_t kDesktop = 1ULL << 62;
constexpr std::uint64_t kBattle = 1ULL << 63;
const Bytes kJpeg{0xFF, 0xD8, 0x01, 0x02, 0xFF, 0xD9};

double mono() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <class Pred>
bool pump(bus::Bus& bus, Pred pred, double seconds = 3) {
    double deadline = mono() + seconds;
    while (!pred()) {
        if (mono() > deadline) return false;
        bus.wait(std::chrono::milliseconds(5));
        bus.dispatch();
    }
    return true;
}

struct Sender {
    int fd = -1;
    explicit Sender(std::uint16_t port) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0)
            throw std::runtime_error("connect failed");
    }
    ~Sender() {
        if (fd >= 0) ::close(fd);
    }
    bool readable(double seconds) {
        pollfd p{fd, POLLIN, 0};
        return ::poll(&p, 1, static_cast<int>(seconds * 1000)) > 0;
    }
    Bytes read(std::size_t n, double seconds = 3) {
        Bytes out;
        double deadline = mono() + seconds;
        while (out.size() < n) {
            if (!readable(std::max(0.0, deadline - mono()))) throw std::runtime_error("read timeout");
            std::uint8_t buffer[64];
            ssize_t k = ::recv(fd, buffer, std::min(sizeof buffer, n - out.size()), 0);
            if (k <= 0) throw std::runtime_error("eof");
            out.insert(out.end(), buffer, buffer + k);
        }
        return out;
    }
    char command(double seconds = 3) { return static_cast<char>(read(1, seconds)[0]); }
    bool closed_by_peer(double seconds = 3) {
        if (!readable(seconds)) return false;
        std::uint8_t b;
        // 읽지 않은 바이트가 남은 채 닫히면 FIN 대신 RST 가 온다(ECONNRESET).
        return ::recv(fd, &b, 1, 0) <= 0;
    }
    void send(const Bytes& bytes) { REQUIRE(::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) == ssize_t(bytes.size())); }
    void frame(const std::string& magic, std::uint64_t sequence, std::uint64_t sender_ns, const Bytes& body,
               std::optional<std::uint32_t> size = std::nullopt) {
        Bytes out(magic.begin(), magic.end());
        for (int s = 56; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(sequence >> s));
        for (int s = 56; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(sender_ns >> s));
        std::uint32_t n = size.value_or(static_cast<std::uint32_t>(body.size()));
        for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(n >> s));
        out.insert(out.end(), body.begin(), body.end());
        send(out);
    }
    void cursor(bool valid, std::int32_t x, std::int32_t y) {
        Bytes out{static_cast<std::uint8_t>(valid)};
        for (auto v : {x, y})
            for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<std::uint8_t>(static_cast<std::uint32_t>(v) >> s));
        send(out);
    }
};

struct Harness {
    bus::Bus bus;
    bus::Recorder<msg::FrameReceived> frames{bus};
    bus::Recorder<msg::FeedStatus> status{bus};
    bus::Recorder<msg::LatestPreview> previews{bus};
    bus::Recorder<msg::CursorCheckResult> cursor{bus};
    bus::Recorder<msg::LogLine> logs{bus};
    std::unique_ptr<adapters::ScreenAdapter> adapter;
    Harness() {
        adapter = std::make_unique<adapters::ScreenAdapter>(bus, adapters::ScreenOptions{"127.0.0.1", 0});
        bus.dispatch();
    }
    ~Harness() { adapter->stop(); }
    std::unique_ptr<Sender> connect() {
        auto sender = std::make_unique<Sender>(adapter->bound_port());
        REQUIRE(sender->command() == 'P');
        return sender;
    }
    // 첫 요청(rate 0 이어도 한 장)에 답해 협상을 끝낸다.
    std::unique_ptr<Sender> negotiated(bool desktop) {
        auto sender = connect();
        REQUIRE(sender->command() == 'F');
        sender->frame("GSC1", 1 | (desktop ? kDesktop : 0), 10, kJpeg);
        REQUIRE(pump(bus, [&] { return frames.size() == 1; }));
        return sender;
    }
    void policy(std::uint64_t id, int rate, msg::ReadingMode mode = msg::ReadingMode::None,
                std::optional<std::int64_t> recording = std::nullopt, double record_until = 0) {
        msg::FramePolicy p;
        p.policy_id = id;
        p.rate = rate;
        p.mode = mode;
        p.recording = recording;
        p.record_until_mono = record_until;
        bus.publish(p);
        bus.dispatch();
    }
    void check(std::int64_t id, int x, int y, double seconds) {
        bus.publish(msg::CursorCheckRequest{id, 3, {x, y}, mono() + seconds});
        bus.dispatch();
    }
};

}  // namespace

TEST_CASE("First request is sent even at rate zero and the header is parsed", "[screen]") {
    Harness h;
    REQUIRE(h.status.size() == 1);
    CHECK_FALSE(h.status.last().connected);
    CHECK(h.status.last().text == "노트북 연결 대기");
    auto sender = h.connect();
    CHECK(sender->command() == 'F');
    sender->frame("GSC1", 77 | kDesktop | kBattle, 123456789, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 1; }));
    const auto& f = h.frames.last();
    CHECK(f.policy_id == 0);
    CHECK(f.connection == 1);
    REQUIRE(f.jpeg);
    CHECK(*f.jpeg == kJpeg);
    CHECK(f.game_visible);
    CHECK(f.detail == "화면 수신 중");
    CHECK_FALSE(f.reason);
    CHECK_FALSE(f.recording);
    CHECK(f.timing.frame_id == 1);
    CHECK(f.timing.sequence == 77);
    CHECK(f.timing.sender_ns == 123456789);
    CHECK(f.timing.bytes == static_cast<std::int64_t>(kJpeg.size()));
    CHECK(f.timing.expected_fps == 1);
    CHECK(f.timing.frame_request == "F");
    CHECK(f.timing.received_at >= f.requested_at);
    CHECK(f.timing.received_wall_ns >= f.timing.request_wall_ns);
    CHECK(h.status.messages[1].connected);
    CHECK(h.status.messages[1].text == "노트북 연결됨");
    // 협상 뒤 rate 0 이면 더 요청하지 않는다.
    CHECK_FALSE(sender->readable(0.3));
    REQUIRE(pump(h.bus, [&] { return !h.previews.empty(); }));
    CHECK(*h.previews.last().jpeg == kJpeg);
    CHECK(h.previews.last().frame_id == 1);
}

TEST_CASE("Rate one asks for exactly one frame per policy", "[screen]") {
    Harness h;
    auto sender = h.negotiated(false);
    h.policy(1, 1, msg::ReadingMode::Pattern);
    CHECK(sender->command() == 'F');
    sender->frame("GSC1", 2, 20, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 2; }));
    CHECK(h.frames.last().policy_id == 1);
    CHECK_FALSE(sender->readable(0.3));
    // 같은 policy_id 를 다시 보내도 새 요청이 아니다.
    h.policy(1, 1, msg::ReadingMode::Pattern);
    CHECK_FALSE(sender->readable(0.2));
    h.policy(2, 1, msg::ReadingMode::Pattern);
    CHECK(sender->command() == 'F');
}

TEST_CASE("A frame keeps the policy it was requested under even if the policy changed meanwhile", "[screen]") {
    Harness h;
    auto sender = h.negotiated(false);
    h.policy(1, 1, msg::ReadingMode::Camera);
    CHECK(sender->command() == 'F');
    h.policy(2, 1, msg::ReadingMode::Retreat);
    sender->frame("GSC1", 2, 20, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 2; }));
    CHECK(h.frames.last().policy_id == 1);
    // 새 조건의 한 장은 다시 요청한다.
    CHECK(sender->command() == 'F');
    sender->frame("GSC1", 3, 30, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 3; }));
    CHECK(h.frames.last().policy_id == 2);
}

TEST_CASE("Empty NONE and FAIL replies carry no JPEG and the single shot is retried", "[screen]") {
    Harness h;
    auto sender = h.negotiated(false);
    h.policy(1, 1);
    CHECK(sender->command() == 'F');
    sender->frame("NONE", 2, 0, {});
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 2; }));
    CHECK_FALSE(h.frames.last().jpeg);
    CHECK_FALSE(h.frames.last().game_visible);
    CHECK(h.frames.last().detail == "거상 창 없음");
    CHECK(sender->command() == 'F');
    sender->frame("FAIL", 3, 0, {});
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 3; }));
    CHECK(h.frames.last().detail == "화면 캡처 대기");
    CHECK(sender->command() == 'F');
    sender->frame("DNON", 4, 0, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 4; }));
    CHECK(h.frames.last().jpeg);
    CHECK_FALSE(h.frames.last().game_visible);
    CHECK(h.frames.last().detail == "거상 창 없음");
    CHECK_FALSE(sender->readable(0.3));
}

TEST_CASE("Recording requests use R with a big-endian id only after desktop control is seen", "[screen]") {
    Harness h;
    auto sender = h.negotiated(true);
    std::int64_t id = 0x0102030405060708;
    h.policy(1, 20, msg::ReadingMode::None, id, mono() + 5);
    CHECK(sender->read(9) == Bytes{'R', 1, 2, 3, 4, 5, 6, 7, 8});
    sender->frame("GSC1", 5 | kDesktop, 50, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 2; }));
    REQUIRE(h.frames.last().recording);
    CHECK(*h.frames.last().recording == id);
    CHECK(h.frames.last().timing.frame_request == "R");
    CHECK(h.frames.last().timing.expected_fps == 20);
}

TEST_CASE("Recording without desktop control sends F but still marks the frame", "[screen]") {
    Harness h;
    auto sender = h.negotiated(false);
    h.policy(1, 20, msg::ReadingMode::None, 42, mono() + 5);
    CHECK(sender->command() == 'F');
    sender->frame("GSC1", 5, 50, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 2; }));
    REQUIRE(h.frames.last().recording);
    CHECK(*h.frames.last().recording == 42);
    CHECK(h.frames.last().timing.frame_request == "F");
}

TEST_CASE("After the recording window the rate drops to ten with a reading mode and to rest without", "[screen]") {
    Harness h;
    auto sender = h.negotiated(true);
    h.policy(1, 20, msg::ReadingMode::None, 42, mono() - 1);
    CHECK_FALSE(sender->readable(0.3));
    h.policy(2, 20, msg::ReadingMode::Camera, 42, mono() - 1);
    CHECK(sender->command() == 'F');
    sender->frame("GSC1", 6 | kDesktop, 60, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 2; }));
    CHECK_FALSE(h.frames.last().recording);
    CHECK(h.frames.last().timing.expected_fps == 10);
}

TEST_CASE("Requests follow the rate with at most half an interval of catch up", "[screen]") {
    Harness h;
    auto sender = h.negotiated(false);
    h.policy(1, 20, msg::ReadingMode::Camera);
    std::vector<double> times;
    for (int i = 0; i < 8; ++i) {
        CHECK(sender->command() == 'F');
        times.push_back(mono());
        sender->frame("GSC1", 10 + i, 0, kJpeg);
    }
    double average = (times.back() - times.front()) / (times.size() - 1);
    CHECK(average > 0.04);
    CHECK(average < 0.07);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 9; }));
    CHECK(h.frames.last().timing.scheduled_at > 0);
    // 미리보기는 최대 10Hz 다.
    CHECK(h.previews.size() < h.frames.size());
}

TEST_CASE("An invalid header drops the connection and a new connection is accepted", "[screen]") {
    Harness h;
    {
        auto sender = h.connect();
        CHECK(sender->command() == 'F');
        sender->frame("JUNK", 1, 0, kJpeg);
        CHECK(sender->closed_by_peer());
    }
    REQUIRE(pump(h.bus, [&] { return !h.status.last().connected && h.status.size() >= 3; }));
    CHECK(h.status.last().text == "노트북 연결 대기");
    REQUIRE(pump(h.bus, [&] { return !h.logs.empty(); }));
    CHECK(h.logs.last().text == "노트북 화면 연결 끊김 · Invalid frame");
    auto again = h.connect();
    CHECK(again->command() == 'F');
    again->frame("GSC1", 1, 0, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 1; }));
    // 연결·끊김마다 세대가 오른다(1 연결, 2 끊김, 3 연결).
    CHECK(h.frames.last().connection == 3);
}

TEST_CASE("Oversized and zero sized JPEG headers drop the connection", "[screen]") {
    Harness h;
    {
        auto sender = h.connect();
        CHECK(sender->command() == 'F');
        sender->frame("GSC1", 1, 0, {}, 16 * 1024 * 1024 + 1);
        CHECK(sender->closed_by_peer());
    }
    auto sender = h.connect();
    CHECK(sender->command() == 'F');
    sender->frame("GSC1", 1, 0, {});
    CHECK(sender->closed_by_peer());
    CHECK(h.frames.empty());
}

TEST_CASE("Unexpected bytes while resting drop the connection", "[screen]") {
    Harness h;
    auto sender = h.negotiated(false);
    sender->send({'?'});
    CHECK(sender->closed_by_peer());
    REQUIRE(pump(h.bus, [&] { return !h.logs.empty(); }));
    CHECK(h.logs.last().text == "노트북 화면 연결 끊김 · Unexpected stream or disconnect");
}

TEST_CASE("Reason frame is requested once and delivered with the reason mark", "[screen]") {
    Harness h;
    auto sender = h.negotiated(true);
    h.bus.publish(msg::RequestReasonFrame{});
    h.bus.dispatch();
    CHECK(sender->command() == 'F');
    sender->frame("NONE", 2 | kDesktop, 0, {});
    // 본문 없는 응답은 버리고 다시 요청한다.
    CHECK(sender->command() == 'F');
    sender->frame("GSC1", 3 | kDesktop, 30, kJpeg);
    REQUIRE(pump(h.bus, [&] { return h.frames.size() == 2; }));
    CHECK(h.frames.last().reason);
    CHECK(h.frames.last().jpeg);
    CHECK_FALSE(sender->readable(0.3));
}

TEST_CASE("Cursor check succeeds within three pixels", "[screen]") {
    Harness h;
    auto sender = h.negotiated(true);
    h.check(9, 100, 200, 0.8);
    CHECK(sender->command() == 'X');
    sender->cursor(true, 103, 197);
    REQUIRE(pump(h.bus, [&] { return !h.cursor.empty(); }));
    const auto& r = h.cursor.last();
    CHECK(r.sequence_id == 9);
    CHECK(r.step == 3);
    CHECK(r.confirmed);
    REQUIRE(r.actual);
    CHECK(*r.actual == msg::PointI{103, 197});
    CHECK(r.detail == "Windows 실제 커서 (103,197)");
}

TEST_CASE("Cursor check asks again until the deadline and then fails", "[screen]") {
    Harness h;
    auto sender = h.negotiated(true);
    h.check(1, 100, 200, 0.2);
    int asked = 0;
    while (sender->readable(0.3)) {
        CHECK(sender->command() == 'X');
        ++asked;
        sender->cursor(true, 104, 200);
    }
    CHECK(asked >= 2);
    REQUIRE(pump(h.bus, [&] { return !h.cursor.empty(); }));
    CHECK_FALSE(h.cursor.last().confirmed);
    CHECK(h.cursor.last().detail == "Windows 실제 커서 (104,200)");
    REQUIRE(h.cursor.last().actual);
}

TEST_CASE("Cursor check stops at an invalid position reply", "[screen]") {
    Harness h;
    auto sender = h.negotiated(true);
    h.check(1, 100, 200, 0.8);
    CHECK(sender->command() == 'X');
    sender->cursor(false, 0, 0);
    REQUIRE(pump(h.bus, [&] { return !h.cursor.empty(); }));
    CHECK_FALSE(h.cursor.last().confirmed);
    CHECK_FALSE(h.cursor.last().actual);
    CHECK(h.cursor.last().detail == "Windows 커서 위치 조회 실패");
    CHECK_FALSE(sender->readable(0.2));
}

TEST_CASE("Cursor check fails at once with an old sender", "[screen]") {
    Harness h;
    auto sender = h.negotiated(false);
    h.check(1, 100, 200, 0.8);
    REQUIRE(pump(h.bus, [&] { return !h.cursor.empty(); }, 0.3));
    CHECK(h.cursor.last().detail == "송신기가 커서 확인을 지원하지 않음");
    CHECK_FALSE(sender->readable(0.2));
}

TEST_CASE("Cursor check without a sender expires as not connected", "[screen]") {
    Harness h;
    h.check(1, 100, 200, 0.1);
    REQUIRE(pump(h.bus, [&] { return !h.cursor.empty(); }));
    CHECK_FALSE(h.cursor.last().confirmed);
    CHECK(h.cursor.last().detail == "노트북 송신기 미연결");
}

TEST_CASE("Cursor check queue holds four requests and rejects the fifth", "[screen]") {
    Harness h;
    for (int i = 1; i <= 5; ++i) h.check(i, 0, 0, 0.3);
    REQUIRE(h.cursor.size() == 1);
    CHECK(h.cursor.last().sequence_id == 5);
    CHECK(h.cursor.last().detail == "커서 확인 대기열이 가득 참");
    REQUIRE(pump(h.bus, [&] { return h.cursor.size() == 5; }));
}

TEST_CASE("A silent cursor reply fails the check and drops the connection", "[screen]") {
    Harness h;
    auto sender = h.negotiated(true);
    h.check(1, 100, 200, 0.8);
    CHECK(sender->command() == 'X');
    REQUIRE(pump(h.bus, [&] { return !h.cursor.empty(); }));
    CHECK(h.cursor.last().detail == "노트북 커서 응답 수신 실패 · timed out");
    CHECK(sender->closed_by_peer());
}

TEST_CASE("Shutdown closes the connection", "[screen]") {
    Harness h;
    auto sender = h.negotiated(false);
    h.bus.publish(msg::Shutdown{});
    h.bus.dispatch();
    CHECK(sender->closed_by_peer(1));
}

TEST_CASE("Bind failure is reported as a feed status", "[screen]") {
    bus::Bus bus;
    bus::Recorder<msg::FeedStatus> status(bus);
    adapters::ScreenAdapter adapter(bus, adapters::ScreenOptions{"192.0.2.250", 0});
    bus.dispatch();
    REQUIRE(status.size() == 1);
    CHECK_FALSE(status.last().connected);
    CHECK(status.last().text.rfind("영상 수신 시작 실패 · [Errno ", 0) == 0);
    CHECK(adapter.bound_port() == 0);
}
