// PacketInterpreter 를 버스에만 붙여 캡처 메시지를 넣고 해석 메시지가 나오는지 본다.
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

using namespace pi;
using interpret::packet::ByteVec;

namespace {

constexpr const char* kServer = "211.233.83.84";
constexpr const char* kClient = "192.168.0.10";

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
        std::uint32_t& seq = from_server ? server_seq : client_seq;
        p.seq = seq;
        p.flags = flags;
        seq += static_cast<std::uint32_t>(payload.size()) + ((flags & 2) ? 1 : 0);
        p.payload = msg::make_bytes(std::move(payload));
        return p;
    }
};

ByteVec s2c(std::uint32_t opcode, ByteVec body) {
    std::size_t total = 7 + body.size();
    ByteVec raw = {static_cast<std::uint8_t>(total), static_cast<std::uint8_t>(total >> 8), 0,
                   static_cast<std::uint8_t>(opcode), static_cast<std::uint8_t>(opcode >> 8),
                   static_cast<std::uint8_t>(opcode >> 16), static_cast<std::uint8_t>(opcode >> 24)};
    raw.insert(raw.end(), body.begin(), body.end());
    return raw;
}

ByteVec battle_start_request() {
    ByteVec raw(24, 0);
    raw[0] = 24;
    for (std::size_t i = 16; i < 20; ++i) {
        raw[i + 3] = interpret::packet::SHORT_CLIENT_MASK[i % 17];
    }
    return raw;
}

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
    void handshake(double wall = 100.0, double mono = 10.0) {
        bus.publish(link.make(false, 0x02, {}, wall, mono));
        bus.publish(link.make(true, 0x12, {}, wall, mono));
    }
};

}  // namespace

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
    CHECK(std::holds_alternative<msg::OtherKind>(f.events.last().decoded));
    CHECK(f.events.last().fields["reason"] == "TCP 누락 또는 끝까지 수신되지 않은 메시지");
    CHECK(f.events.last().meta.status == "unknown");
}

TEST_CASE("PacketInterpreter does not interpret a live stream whose SYN was missed") {
    Fixture f;
    f.start();
    f.bus.publish(f.link.make(true, 0x18, s2c(0x308C, {}), 101, 11));
    f.bus.dispatch();

    REQUIRE(f.events.size() == 1);
    CHECK(f.events.last().kind == "tcp_fragment");
    CHECK(f.events.last().fields["reason"] == "연결 시작 미포착");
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

TEST_CASE("PacketInterpreter reports an interpretation crash once and ignores the rest of that capture") {
    // 맵 항목에 name 이 없는 이름표는 Python 에서 KeyError(ValueError 아님)로 캡처를 멈췄다.
    auto path = std::filesystem::temp_directory_path() / "pi_packet_bad_lookup.json";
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
    CHECK(logs.last().text.rfind("패킷 해석 오류 · ", 0) == 0);
}

TEST_CASE("PacketInterpreter logs when the lookup table cannot be read") {
    bus::Bus bus;
    bus::Recorder<msg::LogLine> logs(bus);
    interpret::PacketInterpreter interpreter(bus, "/nonexistent/gersang_lookup.json");
    bus.dispatch();

    REQUIRE(logs.size() == 1);
    CHECK(logs.last().text.find("/nonexistent/gersang_lookup.json") != std::string::npos);
}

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
