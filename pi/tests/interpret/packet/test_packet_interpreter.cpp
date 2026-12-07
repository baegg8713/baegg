// PacketInterpreter 를 버스에만 붙여 캡처 메시지를 넣고 해석 메시지가 나오는지 본다.
/*
 * [파일 개요] tests/interpret/packet/test_packet_interpreter.cpp
 * (앱으로서 설명) PacketInterpreter 는 해석 계층이 버스에 붙는 유일한 클래스다. 캡처 adapter 가 보낸 CapturedPacket 을 받아
 *   PacketEvent(타입 있는 사건)·ConnectionClosed·PacketDecodeFailed·PacketsInterpreted(역압 확인)를 낸다.
 *   이 파일은 그 입출력 계약과 세대(capture 번호)로 늦은 패킷을 버리는 규칙, 전투 거절 14 교차 확인을 검사한다.
 * (개발지식을 위한 설명) 계층 테스트의 표준 모양: Bus 하나 + 대상 계층 하나 + 출력 메시지마다 Recorder.
 *   입력은 publish 로 넣고 dispatch 한 번으로 처리한 뒤 Recorder 를 확인한다. 캡처 adapter·상태 계층은 붙이지 않는다.
 *   실제 네트워크 없이 TCP 패킷(SYN·ACK·FIN·RST 플래그, seq 번호)을 손으로 만들어 재조립까지 끝에서 끝으로 확인한다.
 */
#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>

#include "bus/bus.hpp"
#include "helpers.hpp"
#include "interpret/packet/decode.hpp"
#include "interpret/packet/packet_interpreter.hpp"
#include "messages/packet.hpp"
#include "messages/storage.hpp"

// (언어/문법 설명) using namespace pi 로 pi::bus·pi::msg 를 bus·msg 로 줄여 쓴다.
using namespace pi;
using interpret::packet::ByteVec;

namespace {

// (언어/문법 설명) constexpr 는 컴파일 시간 상수다. const char* 는 문자열 리터럴(정적 저장 공간)을 가리킨다.
constexpr const char* kServer = "211.233.83.84";
constexpr const char* kClient = "192.168.0.10";

/*
 * (개발지식을 위한 설명) Link 는 서버-클라이언트 TCP 연결 하나를 흉내 내는 테스트 도구다.
 *   방향마다 seq 번호를 들고 있다가 payload 길이만큼(SYN 이면 +1) 올려, 실제 TCP 처럼 이어지는 세그먼트를 만든다.
 *   flags 값: 0x02 SYN, 0x12 SYN+ACK, 0x10 ACK, 0x18 PSH+ACK, 0x11 FIN+ACK, 0x04 RST.
 * (언어/문법 설명) 멤버 기본값(= 1 등)은 생성자가 따로 없어도 객체를 만들 때 들어간다.
 */
struct Link {
    std::uint64_t capture = 1;
    std::uint32_t server_seq = 1000;
    std::uint32_t client_seq = 5000;
    std::int64_t frame = 0;

    msg::CapturedPacket make(bool from_server, std::uint8_t flags, ByteVec payload, double wall, double mono,
                             std::uint16_t port = 8000) {
        msg::CapturedPacket p;
        p.capture = capture;
        p.frame = ++frame;
        p.time_wall = wall;
        p.captured_mono = mono;
        p.src = from_server ? kServer : kClient;
        p.dst = from_server ? kClient : kServer;
        p.sport = from_server ? port : 40000;
        p.dport = from_server ? 40000 : port;
        // (언어/문법 설명) 참조 변수 seq 가 조건에 따라 두 멤버 중 하나를 가리킨다. seq 를 바꾸면 그 멤버가 바뀐다.
        std::uint32_t& seq = from_server ? server_seq : client_seq;
        p.seq = seq;
        p.flags = flags;
        seq += static_cast<std::uint32_t>(payload.size()) + ((flags & 2) ? 1 : 0);
        // (언어/문법 설명) std::move 로 벡터의 메모리 소유권을 넘겨 복사를 피한다. 이후 payload 는 비어 있다고 보고 쓰지 않는다.
        p.payload = msg::make_bytes(std::move(payload));
        return p;
    }
};

// (앱으로서 설명) 서버→클라이언트(S2C) 8000 메시지 형식: [길이 2바이트 LE][0][opcode 4바이트 LE][본문]. 7바이트 헤더다.
ByteVec s2c(std::uint32_t opcode, ByteVec body) {
    std::size_t total = 7 + body.size();
    ByteVec raw = {static_cast<std::uint8_t>(total), static_cast<std::uint8_t>(total >> 8), 0,
                   static_cast<std::uint8_t>(opcode), static_cast<std::uint8_t>(opcode >> 8),
                   static_cast<std::uint8_t>(opcode >> 16), static_cast<std::uint8_t>(opcode >> 24)};
    raw.insert(raw.end(), body.begin(), body.end());
    return raw;
}

// (앱으로서 설명) 클라이언트의 전투 시작 요청(마스킹된 C2S 메시지)을 흉내 낸다. 0 바이트를 마스크와 XOR 하면 마스크 자체가 된다.
ByteVec battle_start_request() {
    ByteVec raw(24, 0);
    raw[0] = 24;
    for (std::size_t i = 16; i < 20; ++i) {
        raw[i + 3] = interpret::packet::SHORT_CLIENT_MASK[i % 17];
    }
    return raw;
}

/*
 * (개발지식을 위한 설명) Fixture 는 각 TEST_CASE 가 새로 만드는 준비 묶음이다(테스트끼리 상태를 공유하지 않는다).
 *   멤버 선언 순서대로 생성되므로 bus 가 먼저 만들어지고, interpreter 와 Recorder 들이 그 bus 에 구독한다.
 * (언어/문법 설명) interpreter{bus, ...} 처럼 멤버를 선언하면서 중괄호로 초기화하는 것을 기본 멤버 초기화자라 한다.
 */
struct Fixture {
    bus::Bus bus;
    interpret::PacketInterpreter interpreter{bus, packet_test::lookup_path()};
    bus::Recorder<msg::PacketEvent> events{bus};
    bus::Recorder<msg::ConnectionClosed> closed{bus};
    bus::Recorder<msg::PacketDecodeFailed> failures{bus};
    bus::Recorder<msg::LogLine> logs{bus};
    Link link;

    void start(std::uint64_t capture = 1, std::string server = kServer) {
        link.capture = capture;
        bus.publish(msg::CaptureStarted{capture, "eth0", std::move(server)});
    }
    // (앱으로서 설명) 실시간 모드는 SYN 을 본 연결만 해석하므로 테스트마다 먼저 SYN, SYN+ACK 를 보낸다.
    void handshake(double wall = 100.0, double mono = 10.0) {
        bus.publish(link.make(false, 0x02, {}, wall, mono));
        bus.publish(link.make(true, 0x12, {}, wall, mono));
    }
};

}  // namespace

// (앱으로서 설명) 두 세그먼트로 나뉜 메시지를 재조립해 사건 하나로 내고, 시각은 첫 세그먼트의 캡처 시각을 쓴다는 것을 확인한다.
TEST_CASE("PacketInterpreter publishes typed packet events with the first segment's capture time") {
    Fixture f;
    f.start();
    f.handshake();
    ByteVec message = s2c(0x061B, {0x34, 0x12, 0xFF, 0xFF, 0x02, 0, 0, 0});
    ByteVec first(message.begin(), message.begin() + 5);
    ByteVec second(message.begin() + 5, message.end());
    f.bus.publish(f.link.make(true, 0x18, first, 101.25, 11.5));
    f.bus.publish(f.link.make(true, 0x18, second, 101.75, 12.0));
    f.bus.dispatch();

    REQUIRE(f.events.size() == 1);
    const msg::PacketEvent& event = f.events.last();
    CHECK(event.kind == "player_id_candidate");
    // (언어/문법 설명) decoded 는 std::variant 라 std::get<타입> 으로 꺼낸다. kind 문자열과 struct 타입이 짝을 이룬다.
    CHECK(std::get<msg::PlayerIdCandidate>(event.decoded).entity_id == 0x1234);
    CHECK(event.fields["entity_id"] == 0x1234);
    CHECK(event.meta.capture == 1);
    CHECK(event.meta.direction == msg::Direction::S2C);
    CHECK(event.meta.server_port == 8000);
    CHECK(event.meta.unix_s == 101.25);
    CHECK(event.meta.captured_mono == 11.5);
    CHECK(event.meta.opcode == std::optional<std::uint16_t>(0x061B));
    CHECK(event.meta.status == "partial");
    CHECK(event.meta.session == 2);
    CHECK(*event.meta.raw == message);
}

// (앱으로서 설명) 서버 포트 8000 쪽에서 온 FIN·RST 만 연결 종료로 본다(클라이언트 FIN, 4011 포트의 FIN 은 제외). 상태 계층이 Offline 으로 바꾸는 근거다.
TEST_CASE("PacketInterpreter reports a server FIN or RST on port 8000 as ConnectionClosed") {
    Fixture f;
    f.start();
    f.handshake();
    f.bus.publish(f.link.make(false, 0x11, {}, 101, 11));
    f.bus.publish(f.link.make(true, 0x11, {}, 102, 12));
    f.bus.publish(f.link.make(true, 0x04, {}, 103, 13));
    f.bus.publish(f.link.make(true, 0x11, {}, 104, 14, 4011));
    f.bus.dispatch();

    REQUIRE(f.closed.size() == 2);
    CHECK(f.closed.messages[0].capture == 1);
    CHECK(f.closed.messages[0].src == kServer);
    CHECK(f.closed.messages[0].sport == 8000);
    CHECK(f.closed.messages[0].dst == kClient);
    CHECK(f.closed.messages[0].dport == 40000);
}

// (앱으로서 설명) 캡처를 다시 시작하면 capture 번호가 오르고, 이전 캡처의 늦은 패킷은 버린다(세대 번호 기법).
TEST_CASE("PacketInterpreter ignores packets of an older capture") {
    Fixture f;
    f.start(1);
    f.start(2);
    f.link.capture = 1;
    f.handshake();
    f.bus.publish(f.link.make(true, 0x18, s2c(0x308C, {}), 101, 11));
    f.bus.publish(f.link.make(true, 0x11, {}, 102, 12));
    f.bus.dispatch();

    CHECK(f.events.empty());
    CHECK(f.closed.empty());
}

// (앱으로서 설명) 캡처가 끝나면 덜 받은 메시지를 tcp_fragment 로 흘려보낸다. 종료 뒤 도착한 나머지 조각은 이어 붙이지 않는다.
TEST_CASE("PacketInterpreter flushes an unfinished message as a tcp fragment when the capture ends") {
    Fixture f;
    f.start();
    f.handshake();
    ByteVec message = s2c(0x308C, {});
    f.bus.publish(f.link.make(true, 0x18, ByteVec(message.begin(), message.begin() + 3), 101, 11));
    f.bus.publish(msg::CaptureEnded{1, ""});
    f.bus.publish(f.link.make(true, 0x18, ByteVec(message.begin() + 3, message.end()), 102, 12));
    f.bus.dispatch();

    REQUIRE(f.events.size() == 1);
    CHECK(f.events.last().kind == "tcp_fragment");
    // (언어/문법 설명) std::holds_alternative<T>(variant) 는 지금 들어 있는 대안이 T 인지 bool 로 알려 준다.
    CHECK(std::holds_alternative<msg::OtherKind>(f.events.last().decoded));
    CHECK(f.events.last().fields["reason"] == "TCP 누락 또는 끝까지 수신되지 않은 메시지");
    CHECK(f.events.last().meta.status == "unknown");
}

// (앱으로서 설명) 이미 접속 중인 연결은 메시지 경계를 알 수 없어 해석하지 않는다. 그래서 앱을 켠 뒤 게임에 재접속해야 한다.
TEST_CASE("PacketInterpreter does not interpret a live stream whose SYN was missed") {
    Fixture f;
    f.start();
    f.bus.publish(f.link.make(true, 0x18, s2c(0x308C, {}), 101, 11));
    f.bus.dispatch();

    REQUIRE(f.events.size() == 1);
    CHECK(f.events.last().kind == "tcp_fragment");
    CHECK(f.events.last().fields["reason"] == "연결 시작 미포착");
}

// (앱으로서 설명) "전투 요청 → 0.1초 안의 0x3239 → 바로 이어지는 0x03F0 코드 14" 를 묶어 거절 14 사건으로 만든다(PacketEvidence 교차 확인).
TEST_CASE("Short response 14 following 0x30DF triggers the rejection photo") {
    Fixture f;
    f.start();
    f.handshake();
    f.bus.publish(f.link.make(true, 0x18, s2c(0x30DF, {0x96, 2, 0xc8, 0xcd, 0, 5, 0x14, 0}), 101, 11));
    f.bus.publish(f.link.make(true, 0x18, s2c(0x03F0, {14, 0, 0, 0}), 101, 11));
    f.bus.dispatch();
    REQUIRE(f.events.size() == 2);
    CHECK(std::get<msg::BattleRejectionResponse>(f.events.messages[1].decoded).code_raw == 14);
}

TEST_CASE("PacketInterpreter turns a field event followed by response 14 into a battle rejection") {
    Fixture f;
    f.start();
    f.handshake();
    f.bus.publish(f.link.make(false, 0x18, battle_start_request(), 101.00, 11.00));
    f.bus.publish(f.link.make(true, 0x18, s2c(0x3239, {7, 0, 0, 0, 8, 0, 0, 0, 9, 0, 0, 0}), 101.04, 11.04));
    f.bus.publish(f.link.make(true, 0x18, s2c(0x03F0, {14, 0, 0, 0}), 101.05, 11.05));
    f.bus.dispatch();

    REQUIRE(f.events.size() == 3);
    CHECK(f.events.messages[0].kind == "battle_start_request_candidate");
    CHECK(std::holds_alternative<msg::BattleStartRequestCandidate>(f.events.messages[0].decoded));
    CHECK(f.events.messages[1].fields["battle_state"] == "event_pending");
    const msg::PacketEvent& rejection = f.events.messages[2];
    CHECK(rejection.kind == "battle_rejection_response");
    CHECK(std::get<msg::BattleRejectionResponse>(rejection.decoded).code_raw == 14);
    CHECK(rejection.fields["event_values_raw"] == msg::Json::array({7, 8, 9}));
    CHECK(rejection.fields["battle_request_to_event_ms"] == 40.0);
    CHECK(rejection.fields["event_to_response_ms"] == 10.0);
}

// (앱으로서 설명) 해석 중 예상 못한 예외가 나면 디코더 상태를 믿을 수 없으므로, 실패를 한 번만 알리고 그 캡처의 나머지 패킷은 버린다.
TEST_CASE("PacketInterpreter reports an interpretation crash once and ignores the rest of that capture") {
    // 맵 항목에 name 이 없는 이름표는 Python 에서 KeyError(ValueError 아님)로 캡처를 멈췄다.
    // (개발지식을 위한 설명) 일부러 망가진 이름표 파일을 임시 디렉터리에 만들어 실패 경로를 재현한다(오류 주입).
    auto path = std::filesystem::temp_directory_path() / "pi_packet_bad_lookup.json";
    // (언어/문법 설명) 이름 없는 임시 ofstream 객체에 바로 << 로 쓰고, 문장이 끝나면 소멸자가 파일을 닫는다.
    std::ofstream(path) << R"({"maps": {"5": {"file": "x.map"}}, "items": {}, "portals": []})";
    bus::Bus bus;
    interpret::PacketInterpreter interpreter(bus, path.string());
    bus::Recorder<msg::PacketEvent> events(bus);
    bus::Recorder<msg::PacketDecodeFailed> failures(bus);
    bus::Recorder<msg::LogLine> logs(bus);
    Link link;
    bus.publish(msg::CaptureStarted{1, "eth0", kServer});
    bus.publish(link.make(false, 0x02, {}, 100, 10, 4011));
    bus.publish(link.make(false, 0x18, {0x0A, 0, 3, 0, 5, 0, 1, 0, 2, 0}, 101, 11, 4011));
    bus.publish(link.make(false, 0x18, {0x04, 0, 4, 0}, 102, 12, 4011));
    bus.dispatch();
    std::filesystem::remove(path);

    REQUIRE(failures.size() == 1);
    CHECK(failures.last().capture == 1);
    CHECK(events.empty());
    REQUIRE(logs.size() == 1);
    // (언어/문법 설명) rfind(접두어, 0) == 0 은 "문자열이 접두어로 시작한다"를 검사하는 관용구다(C++20 에서는 starts_with 도 있다).
    CHECK(logs.last().text.rfind("패킷 해석 오류 · ", 0) == 0);
}

// (앱으로서 설명) 이름표 파일이 없어도 앱이 죽지 않고 로그만 남긴다(읽기 실패에도 기본값으로 뜨는 원칙).
TEST_CASE("PacketInterpreter logs when the lookup table cannot be read") {
    bus::Bus bus;
    bus::Recorder<msg::LogLine> logs(bus);
    interpret::PacketInterpreter interpreter(bus, "/nonexistent/gersang_lookup.json");
    bus.dispatch();

    REQUIRE(logs.size() == 1);
    CHECK(logs.last().text.find("/nonexistent/gersang_lookup.json") != std::string::npos);
}

// (앱으로서 설명) 역압(backpressure) 확인: 현재 캡처 패킷 256개마다 누적 개수를 보내고, 이전 캡처(stale)의 패킷은 세지 않는다.
// (개발지식을 위한 설명) 캡처 스레드는 이 누적 확인으로 "보낸 수 − 확인 수 < 4096" 을 지켜 버스 큐가 무한히 커지지 않게 한다.
TEST_CASE("PacketInterpreter acknowledges current capture packets in batches with a cumulative count") {
    Fixture f;
    bus::Recorder<msg::PacketsInterpreted> acks{f.bus};
    f.start(1);
    Link stale;
    stale.capture = 7;
    for (int i = 0; i < 600; ++i) {
        f.bus.publish(f.link.make(false, 0x10, {}, 100, 10));
        f.bus.publish(stale.make(false, 0x10, {}, 100, 10));
    }
    f.bus.dispatch();

    REQUIRE(acks.size() == 2);
    CHECK(acks.messages[0].capture == 1);
    CHECK(acks.messages[0].processed == 256);
    CHECK(acks.messages[1].capture == 1);
    CHECK(acks.messages[1].processed == 512);

    // 새 캡처는 0 부터 다시 센다.
    f.start(2);
    for (int i = 0; i < 256; ++i) f.bus.publish(f.link.make(false, 0x10, {}, 100, 10));
    f.bus.dispatch();
    REQUIRE(acks.size() == 3);
    CHECK(acks.last().capture == 2);
    CHECK(acks.last().processed == 256);
}

// (앱으로서 설명) 해석 오류 뒤 버리는 패킷도 세어야 캡처 스레드가 역압 대기에서 영원히 멈추지 않는다.
TEST_CASE("PacketInterpreter keeps acknowledging packets it ignores after an interpretation crash") {
    auto path = std::filesystem::temp_directory_path() / "pi_packet_bad_lookup_ack.json";
    std::ofstream(path) << R"({"maps": {"5": {"file": "x.map"}}, "items": {}, "portals": []})";
    bus::Bus bus;
    interpret::PacketInterpreter interpreter(bus, path.string());
    bus::Recorder<msg::PacketDecodeFailed> failures(bus);
    bus::Recorder<msg::PacketsInterpreted> acks(bus);
    Link link;
    bus.publish(msg::CaptureStarted{1, "eth0", kServer});
    bus.publish(link.make(false, 0x02, {}, 100, 10, 4011));
    bus.publish(link.make(false, 0x18, {0x0A, 0, 3, 0, 5, 0, 1, 0, 2, 0}, 101, 11, 4011));
    for (int i = 0; i < 254; ++i) bus.publish(link.make(false, 0x10, {}, 102, 12, 4011));
    bus.dispatch();
    std::filesystem::remove(path);

    REQUIRE(failures.size() == 1);
    REQUIRE(acks.size() == 1);
    CHECK(acks.last().capture == 1);
    CHECK(acks.last().processed == 256);
}
