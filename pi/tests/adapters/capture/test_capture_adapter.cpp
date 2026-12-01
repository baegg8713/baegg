// 캡처 adapter 버스 종단 테스트: pcap 파일("file:<경로>")을 만들어 캡처 경로를 그대로 돌린다.
/*
 * [파일 개요] tests/adapters/capture/test_capture_adapter.cpp
 * (앱으로서 설명) 캡처 adapter 는 앱의 첫 번째 입력 통로다. 노트북이 Pi 를 거쳐 게임 서버와 주고받는 TCP 패킷(포트 8000·4011)을
 *   libpcap 으로 잡아 CapturedPacket 메시지로 버스에 올린다. 여기서는 그 경로 전체(시작·필터·링크 형식 해석·최근 패킷 저장·
 *   역압·중지)를 시험한다.
 * (개발지식을 위한 설명) 실제 네트워크 대신 "file:<경로>" 캡처를 쓴다. 테스트가 바이트 단위로 IPv4/TCP 패킷을 조립해
 *   pcap 파일로 쓰고(write_pcap), adapter 는 운영과 같은 libpcap 코드로 그 파일을 읽는다(외부 경계를 실제와 가까운 것으로 시험).
 *   adapter 는 자기 캡처 스레드를 돌리므로 결과가 비동기로 온다. pump() 가 조건이 참이 될 때까지 bus.wait + dispatch 를
 *   되풀이하고 제한 시간(5초)을 넘기면 false 를 돌려준다(sleep 으로 막연히 기다리지 않는 폴링 패턴).
 *   TempDir 은 RAII 로 임시 디렉터리를 만들고 소멸자에서 지운다.
 * (언어/문법 설명) TEST_CASE 의 두 번째 인자 "[capture]" 는 Catch2 태그다. ./test_adapters "[capture]" 처럼 골라 실행할 수 있다.
 */
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <pcap/pcap.h>

#include "adapters/capture/capture_adapter.hpp"
#include "adapters/capture/frame_parse.hpp"
#include "bus/bus.hpp"
#include "messages/packet.hpp"
#include "messages/storage.hpp"
#include "messages/ui.hpp"

// (언어/문법 설명) namespace 별칭: std::filesystem 을 fs 로 짧게 부른다.
namespace fs = std::filesystem;
using namespace pi;
using Bytes = std::vector<std::uint8_t>;

namespace {

// (언어/문법 설명) RAII: 생성자에서 자원을 얻고(mkdtemp) 소멸자(~TempDir)에서 돌려준다. 테스트가 실패해 중간에 빠져나가도 정리된다.
struct TempDir {
    fs::path path;
    TempDir() {
        // (언어/문법 설명) mkdtemp 는 XXXXXX 를 바꿔 쓰므로 문자열 리터럴이 아니라 수정 가능한 char 배열이어야 한다.
        char pattern[] = "/tmp/pi_capture_test_XXXXXX";
        path = mkdtemp(pattern);
    }
    ~TempDir() { fs::remove_all(path); }
};

// (개발지식을 위한 설명) pump 는 비동기 결과를 기다리는 폴링 helper 다. Pred 는 "다 됐나?"를 묻는 람다다.
template <class Pred>
bool pump(bus::Bus& bus, Pred pred, double seconds = 5) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    while (!pred()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        bus.wait(std::chrono::milliseconds(10));
        bus.dispatch();
    }
    return true;
}

// (개발지식을 위한 설명) 네트워크 바이트 순서는 big-endian(상위 바이트 먼저)이다. put16·put32 가 그 순서로 쓴다.
// (언어/문법 설명) v >> 8 은 오른쪽 시프트로 상위 바이트를 꺼내고, static_cast<uint8_t> 는 하위 8비트만 남긴다.
void put16(Bytes& out, unsigned v) {
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v));
}

void put32(Bytes& out, std::uint32_t v) {
    put16(out, v >> 16);
    put16(out, v & 0xFFFF);
}

// (개발지식을 위한 설명) Seg 는 TCP 세그먼트 하나의 필드다. flags 0x10 = ACK, protocol 6 = TCP. 기본값을 두고 테스트가 필요한 것만 바꾼다.
struct Seg {
    std::array<std::uint8_t, 4> src{192, 0, 2, 1};
    std::array<std::uint8_t, 4> dst{192, 0, 2, 2};
    std::uint16_t sport = 8000;
    std::uint16_t dport = 12345;
    std::uint32_t seq = 0;
    std::uint32_t ack = 10;
    std::uint8_t flags = 0x10;
    Bytes payload;
    std::uint16_t frag = 0;
    std::uint8_t protocol = 6;
};

// (개발지식을 위한 설명) ipv4 는 IPv4 헤더(20바이트, 0x45 = 버전4·헤더길이5워드) + TCP 헤더(20바이트, 0x50) + payload 를 직접 조립한다.
Bytes ipv4(const Seg& s) {
    Bytes tcp;
    put16(tcp, s.sport);
    put16(tcp, s.dport);
    put32(tcp, s.seq);
    put32(tcp, s.ack);
    tcp.push_back(0x50);
    tcp.push_back(s.flags);
    put16(tcp, 65535);
    put16(tcp, 0);
    put16(tcp, 0);
    tcp.insert(tcp.end(), s.payload.begin(), s.payload.end());
    Bytes ip{0x45, 0};
    put16(ip, static_cast<unsigned>(20 + tcp.size()));
    put16(ip, 1);
    put16(ip, s.frag);
    ip.push_back(64);
    ip.push_back(s.protocol);
    put16(ip, 0);
    ip.insert(ip.end(), s.src.begin(), s.src.end());
    ip.insert(ip.end(), s.dst.begin(), s.dst.end());
    ip.insert(ip.end(), tcp.begin(), tcp.end());
    return ip;
}

// (개발지식을 위한 설명) 링크 계층 헤더 세 가지를 만든다: Ethernet(+VLAN 태그), Linux cooked SLL·SLL2. 캡처 인터페이스마다 형식이 다르다.
Bytes ethernet(const Bytes& ip, int vlans = 0, std::uint16_t ethertype = 0x0800) {
    Bytes out(12, 0xAA);
    for (int i = 0; i < vlans; ++i) {
        put16(out, i == 0 ? 0x88A8 : 0x8100);
        put16(out, 100 + i);
    }
    put16(out, ethertype);
    out.insert(out.end(), ip.begin(), ip.end());
    out.resize(std::max<std::size_t>(out.size(), 60), 0);  // 이더넷 패딩: total length 로 잘려야 한다
    return out;
}

Bytes sll(const Bytes& ip) {
    Bytes out{0, 0, 0, 1, 0, 6, 1, 2, 3, 4, 5, 6, 0, 0};
    put16(out, 0x0800);
    out.insert(out.end(), ip.begin(), ip.end());
    return out;
}

Bytes sll2(const Bytes& ip) {
    Bytes out;
    put16(out, 0x0800);
    put16(out, 0);
    put32(out, 2);
    put16(out, 1);
    out.push_back(0);
    out.push_back(6);
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(i));
    out.insert(out.end(), ip.begin(), ip.end());
    return out;
}

struct Frame {
    double time = 0;
    Bytes bytes;
};

// (개발지식을 위한 설명) pcap_open_dead + pcap_dump 로 실제 장치 없이 pcap 파일을 만든다. 캡처 adapter 가 읽을 입력 파일이다.
void write_pcap(const fs::path& path, int linktype, const std::vector<Frame>& frames) {
    pcap_t* dead = pcap_open_dead(linktype, 262144);
    pcap_dumper_t* dumper = pcap_dump_open(dead, path.c_str());
    REQUIRE(dumper);
    for (const auto& frame : frames) {
        pcap_pkthdr header{};
        header.ts.tv_sec = static_cast<time_t>(frame.time);
        header.ts.tv_usec = static_cast<suseconds_t>(std::llround((frame.time - header.ts.tv_sec) * 1e6));
        header.caplen = header.len = static_cast<bpf_u_int32>(frame.bytes.size());
        // (언어/문법 설명) reinterpret_cast 는 포인터 타입을 비트 그대로 바꿔 읽는다. C 라이브러리 API 의 타입 요구 때문에 쓴다.
        pcap_dump(reinterpret_cast<u_char*>(dumper), &header, frame.bytes.data());
    }
    pcap_dump_close(dumper);
    pcap_close(dead);
}

std::vector<Frame> python_snapshot_frames() {
    // legacy/tests/test_packet_snapshot.py 와 같은 72개: 홀수 번호만 2바이트 payload.
    std::vector<Frame> frames;
    for (std::uint32_t n = 1; n <= 72; ++n) {
        Seg s;
        s.seq = n * 2;
        if (n % 2) s.payload = {static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(n)};
        frames.push_back({1780000000.0 + n, ethernet(ipv4(s))});
    }
    return frames;
}

/*
 * (개발지식을 위한 설명) Harness 는 버스 + 캡처 adapter 하나 + 출력 Recorder 들의 묶음이다. 다른 계층(패킷 해석 등)은 붙이지 않는다.
 *   그래서 이 테스트는 "캡처 adapter 가 버스에 무엇을 내는가"만 본다. start() 는 UI 의 StartCapture 명령을 흉내 낸다.
 */
struct Harness {
    bus::Bus bus;
    TempDir dir;
    bus::Recorder<msg::CapturedPacket> packets{bus};
    bus::Recorder<msg::CaptureStarted> started{bus};
    bus::Recorder<msg::CaptureEnded> ended{bus};
    bus::Recorder<msg::CommandReply> replies{bus};
    bus::Recorder<msg::LogLine> logs{bus};
    std::unique_ptr<adapters::CaptureAdapter> adapter;
    Harness() {
        adapter = std::make_unique<adapters::CaptureAdapter>(
            bus, adapters::CaptureOptions{(dir.path / "packet_snapshots").string()});
    }
    void start(const std::string& name, const std::string& server = "", std::uint64_t id = 1) {
        bus.publish(msg::StartCapture{id, name, server});
        bus.dispatch();
    }
    const msg::CommandReply* reply(std::uint64_t id) {
        for (const auto& r : replies.messages)
            if (r.request_id == id) return &r;
        return nullptr;
    }
};

}  // namespace

namespace {

msg::PacketEvent record(std::uint64_t capture, const std::string& kind, std::uint16_t opcode, double unix_s) {
    msg::PacketEvent event;
    event.meta.capture = capture;
    event.meta.direction = msg::Direction::S2C;
    event.meta.server_port = 8000;
    event.meta.src = "192.0.2.1";
    event.meta.sport = 8000;
    event.meta.dst = "192.0.2.2";
    event.meta.dport = 12345;
    event.meta.session = 3;
    event.meta.unix_s = unix_s;
    event.meta.opcode = opcode;
    event.meta.status = "decoded";
    event.meta.raw = msg::make_bytes({0x0A, 0x00, 0x17});
    event.kind = kind;
    event.fields = nlohmann::json{{"kind", kind}, {"value", 1}};
    return event;
}

}  // namespace

// (앱으로서 설명) '현재 패킷저장' 은 이동 메시지를 뺀 최근 게임 메시지 100개를 받은 순서대로 남기고, 뺀 이동 메시지 수를 알린다.
TEST_CASE("Snapshot keeps the last hundred game messages without movement", "[capture]") {
    Harness h;
    Seg s;
    fs::path file = h.dir.path / "one.pcap";
    write_pcap(file, DLT_EN10MB, {{1.0, ethernet(ipv4(s))}});
    h.start("file:" + file.string());
    REQUIRE(pump(h.bus, [&] { return !h.ended.empty(); }));
    for (int i = 0; i < 130; ++i) {
        h.bus.publish(record(1, "satiety_candidate", 0x1772, 1780000000.0 + i));
        if (i % 2 == 0) h.bus.publish(record(1, "entity_position_updates", 0x03EE, 1780000000.0 + i));
    }
    h.bus.publish(record(1, "client_movement_candidate", 0, 1780000200.0));
    h.bus.dispatch();

    fs::path output = h.dir.path / "packet_snapshots";
    h.bus.publish(msg::SaveRecentPackets{7});
    h.bus.dispatch();
    REQUIRE(pump(h.bus, [&] { return h.reply(7) != nullptr; }));
    const auto* reply = h.reply(7);
    REQUIRE(reply->ok);

    std::vector<fs::path> files(fs::directory_iterator(output), fs::directory_iterator{});
    REQUIRE(files.size() == 1);
    CHECK(reply->message == "최근 패킷 100개 저장 · 이동 메시지 66개 제외 · " + files[0].string());
    CHECK(std::regex_match(files[0].filename().string(), std::regex(R"(packets_\d{8}_\d{6}_\d{6}\.jsonl)")));
    std::ifstream in(files[0]);
    std::vector<nlohmann::json> rows;
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        lines.push_back(line);
        rows.push_back(nlohmann::json::parse(line));
    }
    REQUIRE(rows.size() == 100);
    CHECK(rows[0]["unix_s"] == 1780000030.0);
    CHECK(rows.back()["unix_s"] == 1780000129.0);
    for (const auto& row : rows) CHECK(row["kind"] == "satiety_candidate");
    CHECK(lines[0].rfind("{\"schema\": \"gersang.record/1\", \"time\": ", 0) == 0);
    CHECK(lines[0].find(", \"unix_s\": 1780000030.0, \"direction\": \"S2C\", \"server_port\": 8000, \"src\": \"192.0.2.1\", "
                        "\"sport\": 8000, \"dst\": \"192.0.2.2\", \"dport\": 12345, \"session\": 3, \"opcode\": \"0x1772\", "
                        "\"kind\": \"satiety_candidate\", \"status\": \"decoded\", \"length\": 3, \"raw_hex\": \"0a0017\", "
                        "\"decoded\": {\"kind\": \"satiety_candidate\", \"value\": 1}}") != std::string::npos);
}

// (앱으로서 설명) 캡처 패킷에 pcap 시각·steady 시각·프레임 번호·캡처 세대가 실린다(세대로 이전 캡처의 늦은 패킷을 버린다).
TEST_CASE("Captured packets carry pcap time, steady time, frame number and capture generation", "[capture]") {
    Harness h;
    Seg s;
    s.seq = 0xFFFFFFF0;
    s.ack = 7;
    s.flags = 0x18;
    s.payload = {1, 2, 3};
    fs::path file = h.dir.path / "one.pcap";
    write_pcap(file, DLT_EN10MB, {{1780000000.25, ethernet(ipv4(s))}});
    double before = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    h.start("file:" + file.string(), "192.0.2.1");
    REQUIRE(pump(h.bus, [&] { return !h.ended.empty(); }));
    REQUIRE(h.started.size() == 1);
    CHECK(h.started.last().server == "192.0.2.1");
    REQUIRE(h.packets.size() == 1);
    const auto& p = h.packets.last();
    CHECK(p.capture == 1);
    CHECK(p.frame == 1);
    CHECK(p.time_wall == 1780000000.25);
    CHECK(p.captured_mono >= before);
    CHECK(p.src == "192.0.2.1");
    CHECK(p.dst == "192.0.2.2");
    CHECK(p.sport == 8000);
    CHECK(p.dport == 12345);
    CHECK(p.seq == 0xFFFFFFF0);
    CHECK(p.ack == 7);
    CHECK(p.flags == 0x18);
    CHECK(*p.payload == Bytes{1, 2, 3});
    REQUIRE(h.reply(1));
    CHECK(h.reply(1)->ok);
}

// (앱으로서 설명) 캡처 필터가 게임 포트(8000·4011)와 지정한 서버 주소만 남긴다.
TEST_CASE("Capture filter keeps only game ports and the given server host", "[capture]") {
    Harness h;
    Seg game;
    Seg login;
    login.sport = 4011;
    Seg web;
    web.sport = 443;
    Seg other_host;
    other_host.src = {10, 0, 0, 9};
    other_host.dst = {10, 0, 0, 8};
    fs::path file = h.dir.path / "mixed.pcap";
    write_pcap(file, DLT_EN10MB,
               {{1.0, ethernet(ipv4(game))}, {2.0, ethernet(ipv4(web))}, {3.0, ethernet(ipv4(login))},
                {4.0, ethernet(ipv4(other_host))}});
    h.start("file:" + file.string(), "192.0.2.1");
    REQUIRE(pump(h.bus, [&] { return !h.ended.empty(); }));
    REQUIRE(h.packets.size() == 2);
    CHECK(h.packets.messages[0].sport == 8000);
    CHECK(h.packets.messages[1].sport == 4011);
    // frame 은 필터를 통과한 프레임 번호다(tshark frame.number 처럼).
    CHECK(h.packets.messages[0].frame == 1);
    CHECK(h.packets.messages[1].frame == 2);
}

// (앱으로서 설명) Linux cooked(SLL) 형식 파일도 libpcap 으로 읽는다.
TEST_CASE("Linux cooked capture files are read through libpcap", "[capture]") {
    Harness h;
    Seg s;
    s.payload = {9};
    fs::path file = h.dir.path / "sll.pcap";
    write_pcap(file, DLT_LINUX_SLL, {{5.0, sll(ipv4(s))}});
    h.start("file:" + file.string());
    REQUIRE(pump(h.bus, [&] { return !h.ended.empty(); }));
    REQUIRE(h.packets.size() == 1);
    CHECK(*h.packets.last().payload == Bytes{9});
}

// (앱으로서 설명) 프레임 해석기가 VLAN 태그 Ethernet, SLL, SLL2, raw IP 에서 IP/TCP 를 찾아낸다.
TEST_CASE("Frame parser handles Ethernet with VLAN tags, SLL, SLL2 and raw IP", "[capture]") {
    using adapters::capture_detail::parse_tcp_frame;
    Seg s;
    s.payload = {0xAB, 0xCD};
    Bytes ip = ipv4(s);
    for (const auto& [linktype, frame] : std::vector<std::pair<int, Bytes>>{
             {DLT_EN10MB, ethernet(ip)},
             {DLT_EN10MB, ethernet(ip, 2)},
             {DLT_LINUX_SLL, sll(ip)},
             {DLT_LINUX_SLL2, sll2(ip)},
             {DLT_RAW, ip},
             {101, ip}}) {
        auto parsed = parse_tcp_frame(linktype, frame.data(), frame.size());
        REQUIRE(parsed);
        CHECK(parsed->src == "192.0.2.1");
        CHECK(parsed->dport == 12345);
        // 이더넷 패딩은 IP total length 로 잘린다.
        CHECK(parsed->payload == Bytes{0xAB, 0xCD});
    }
}

// (앱으로서 설명) IP 조각의 뒷부분·IPv6·UDP·잘린 헤더는 버린다(게임 해석에 쓸 수 없는 입력).
TEST_CASE("Frame parser drops later IP fragments, IPv6, UDP and truncated headers", "[capture]") {
    using adapters::capture_detail::parse_tcp_frame;
    Seg later;
    later.frag = 0x0010;  // offset 16*8
    Seg first;
    first.frag = 0x2000;  // MF 만 선 첫 조각은 TCP 헤더가 있어 남긴다
    Seg udp;
    udp.protocol = 17;
    auto ok = [&](const Bytes& frame) { return parse_tcp_frame(DLT_EN10MB, frame.data(), frame.size()).has_value(); };
    CHECK_FALSE(ok(ethernet(ipv4(later))));
    CHECK(ok(ethernet(ipv4(first))));
    CHECK_FALSE(ok(ethernet(ipv4(udp))));
    CHECK_FALSE(ok(ethernet(ipv4(first), 0, 0x86DD)));
    Bytes cut = ethernet(ipv4(first));
    cut.resize(14 + 20 + 10);
    CHECK_FALSE(parse_tcp_frame(DLT_EN10MB, cut.data(), cut.size()).has_value());
    Bytes raw6 = ipv4(first);
    raw6[0] = 0x60;
    CHECK_FALSE(parse_tcp_frame(DLT_RAW, raw6.data(), raw6.size()).has_value());
}

// (앱으로서 설명) 캡처 중 다시 시작하면 거부되고, 중지하면 빈 사유로 CaptureEnded 를 낸다.
TEST_CASE("Start is rejected while a capture is active and stop ends it with an empty reason", "[capture]") {
    Harness h;
    fs::path fifo = h.dir.path / "live.fifo";
    REQUIRE(mkfifo(fifo.c_str(), 0600) == 0);
    h.start("file:" + fifo.string(), "", 1);
    REQUIRE(h.reply(1));
    CHECK(h.reply(1)->ok);

    h.start("file:" + fifo.string(), "", 2);
    REQUIRE(h.reply(2));
    CHECK_FALSE(h.reply(2)->ok);
    CHECK(h.reply(2)->error == "기존 캡처를 먼저 중지하세요.");

    h.bus.publish(msg::StopCapture{3});
    h.bus.dispatch();
    REQUIRE(h.reply(3));
    CHECK(h.reply(3)->ok);
    // 오프라인 읽기는 파일 끝에서 깨어나므로 쓰는 쪽을 닫아 준다.
    int fd = ::open(fifo.c_str(), O_WRONLY);
    REQUIRE(fd >= 0);
    ::close(fd);
    REQUIRE(pump(h.bus, [&] { return !h.ended.empty(); }));
    CHECK(h.ended.last().reason.empty());
    CHECK(h.logs.empty());

    // 끝난 뒤에는 새 캡처를 시작할 수 있고 세대가 오른다.
    fs::path file = h.dir.path / "after.pcap";
    write_pcap(file, DLT_EN10MB, python_snapshot_frames());
    h.start("file:" + file.string(), "", 4);
    REQUIRE(h.reply(4));
    CHECK(h.reply(4)->ok);
    REQUIRE(pump(h.bus, [&] { return h.ended.size() == 2; }));
    CHECK(h.started.last().capture == 2);
    CHECK(h.ended.last().capture == 2);
}

// (앱으로서 설명) 패킷 해석 계층이 해석 실패(PacketDecodeFailed)를 알리면 현재 캡처를 그 사유로 멈춘다.
TEST_CASE("Decode failure for the current capture stops it with the decode reason", "[capture]") {
    Harness h;
    fs::path fifo = h.dir.path / "decode.fifo";
    REQUIRE(mkfifo(fifo.c_str(), 0600) == 0);
    h.start("file:" + fifo.string());
    int fd = ::open(fifo.c_str(), O_WRONLY);
    REQUIRE(fd >= 0);
    fs::path file = h.dir.path / "one.pcap";
    Seg s;
    write_pcap(file, DLT_EN10MB, {{1.0, ethernet(ipv4(s))}});
    auto bytes = std::ifstream(file, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(bytes)), std::istreambuf_iterator<char>());
    REQUIRE(::write(fd, content.data(), content.size()) == static_cast<ssize_t>(content.size()));
    REQUIRE(pump(h.bus, [&] { return h.packets.size() == 1; }));

    h.bus.publish(msg::PacketDecodeFailed{99, "다른 세대"});
    h.bus.publish(msg::PacketDecodeFailed{1, "opcode 0x1234 길이 오류"});
    h.bus.dispatch();
    ::close(fd);
    REQUIRE(pump(h.bus, [&] { return !h.ended.empty(); }));
    CHECK(h.ended.last().reason == "패킷 해석 오류 · opcode 0x1234 길이 오류");
}

// (앱으로서 설명) 없는 캡처 파일을 열면 읽을 수 있는 오류 문구로 캡처를 끝낸다.
TEST_CASE("Opening a missing capture file ends the capture with a readable error", "[capture]") {
    Harness h;
    h.start("file:" + (h.dir.path / "missing.pcap").string());
    REQUIRE(pump(h.bus, [&] { return !h.ended.empty(); }));
    CHECK(h.ended.last().reason.rfind("캡처 파일 열기 실패 · ", 0) == 0);
    REQUIRE(h.logs.size() == 1);
    CHECK(h.logs.last().text == "캡처 오류: " + h.ended.last().reason);
}

// (앱으로서 설명) 시작 명령의 인터페이스 이름·서버 주소를 검증한다.
TEST_CASE("Start validates interface and server address", "[capture]") {
    Harness h;
    h.start("", "", 1);
    REQUIRE(h.reply(1));
    CHECK(h.reply(1)->error == "어댑터를 선택하세요.");
    h.start("eth0", "300.1.1.1", 2);
    REQUIRE(h.reply(2));
    CHECK_FALSE(h.reply(2)->ok);
    CHECK(h.reply(2)->error == "'300.1.1.1' does not appear to be an IPv4 address");
    CHECK(h.started.empty());
}

// (앱으로서 설명) 저장할 패킷이 없으면 Python 판과 같은 문구로 실패한다.
TEST_CASE("Saving with no packets fails with the Python message", "[capture]") {
    Harness h;
    h.bus.publish(msg::SaveRecentPackets{5});
    h.bus.dispatch();
    REQUIRE(pump(h.bus, [&] { return h.reply(5) != nullptr; }));
    CHECK_FALSE(h.reply(5)->ok);
    CHECK(h.reply(5)->error == "저장할 패킷이 없습니다. 패킷 캡처를 먼저 시작하세요.");
}

// (앱으로서 설명) 새 캡처는 최근 패킷 목록을 비우고, 이전 캡처의 늦은 메시지는 넣지 않는다.
TEST_CASE("A new capture clears the recent message list and ignores late messages of the old capture", "[capture]") {
    Harness h;
    Seg s;
    fs::path first = h.dir.path / "first.pcap";
    write_pcap(first, DLT_EN10MB, {{1.0, ethernet(ipv4(s))}});
    h.start("file:" + first.string(), "", 1);
    REQUIRE(pump(h.bus, [&] { return h.ended.size() == 1; }));
    for (int i = 0; i < 5; ++i) h.bus.publish(record(1, "satiety_candidate", 0x1772, 1.0 + i));
    h.bus.publish(record(1, "entity_position_updates", 0x03EE, 9.0));
    h.bus.dispatch();
    fs::path second = h.dir.path / "second.pcap";
    write_pcap(second, DLT_EN10MB, {{1.0, ethernet(ipv4(s))}});
    h.start("file:" + second.string(), "", 2);
    REQUIRE(pump(h.bus, [&] { return h.ended.size() == 2; }));
    h.bus.publish(record(1, "satiety_candidate", 0x1772, 20.0));
    h.bus.publish(record(2, "combat_mode", 0x0619, 21.0));
    h.bus.publish(record(2, "player_id_candidate", 0x061B, 22.0));
    h.bus.publish(msg::SaveRecentPackets{3});
    h.bus.dispatch();
    REQUIRE(pump(h.bus, [&] { return h.reply(3) != nullptr; }));
    REQUIRE(h.reply(3)->ok);
    CHECK(h.reply(3)->message.rfind("최근 패킷 2개 저장 · 이동 메시지 0개 제외 · ", 0) == 0);
}

// (앱으로서 설명) 인터페이스 목록 요청은 목록이나 읽을 수 있는 오류로 답한다(UI 의 인터페이스 선택 상자).
TEST_CASE("Listing interfaces answers with a list or a readable error", "[capture]") {
    Harness h;
    bus::Recorder<msg::InterfacesListed> listed(h.bus);
    h.bus.publish(msg::ListInterfaces{11});
    h.bus.dispatch();
    REQUIRE(pump(h.bus, [&] { return h.reply(11) != nullptr; }));
    REQUIRE(listed.size() == 1);
    CHECK(listed.last().names.size() == listed.last().descriptions.size());
    CHECK(h.reply(11)->ok == listed.last().error.empty());
    if (listed.last().error.empty()) CHECK_FALSE(listed.last().names.empty());
}

// (앱으로서 설명) 저장 파일의 시각 문자열이 Python isoformat(밀리초·시간대 오프셋)과 같다.
TEST_CASE("Local time matches Python isoformat with milliseconds and offset", "[capture]") {
    auto text = adapters::capture_detail::local_time(1780000000.9995);
    CHECK(std::regex_match(text, std::regex(R"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.999[+-]\d\d:\d\d)")));
    CHECK(adapters::capture_detail::capture_filter("") == "ip and tcp and (port 8000 or port 4011)");
    CHECK(adapters::capture_detail::capture_filter("1.2.3.4") ==
          "ip and tcp and (port 8000 or port 4011) and host 1.2.3.4");
}

namespace {

std::vector<Frame> many_frames(std::uint32_t count) {
    std::vector<Frame> frames;
    frames.reserve(count);
    for (std::uint32_t n = 1; n <= count; ++n) {
        Seg s;
        s.seq = n;
        frames.push_back({1780000000.0 + n * 0.001, ethernet(ipv4(s))});
    }
    return frames;
}

}  // namespace

/*
 * (앱으로서 설명) 역압(backpressure): 해석 계층이 PacketsInterpreted 로 처리했다고 알려 주기 전에는 4096 개 넘게 앞서 보내지 않는다.
 * (개발지식을 위한 설명) 생산자(캡처 스레드)가 소비자(엔진)보다 빠를 때 메모리가 끝없이 늘지 않게 하는 흐름 제어다.
 *   이 테스트는 해석 계층 없이 adapter 만 붙여 4096 에서 멈추는지, 확인 메시지를 직접 보내면 다시 흐르는지 본다.
 */
TEST_CASE("Capture stops sending at the backlog limit until interpretation is acknowledged", "[capture]") {
    Harness h;
    fs::path file = h.dir.path / "many.pcap";
    write_pcap(file, DLT_EN10MB, many_frames(5000));
    h.start("file:" + file.string());
    REQUIRE(pump(h.bus, [&] { return h.packets.size() >= 4096; }));
    // 해석 확인이 없으면 상한에서 더 보내지 않는다.
    CHECK_FALSE(pump(h.bus, [&] { return h.packets.size() > 4096 || !h.ended.empty(); }, 0.3));
    CHECK(h.packets.size() == 4096);

    // 다른 세대의 확인은 풀지 않는다.
    h.bus.publish(msg::PacketsInterpreted{99, 5000});
    CHECK_FALSE(pump(h.bus, [&] { return h.packets.size() > 4096; }, 0.2));

    h.bus.publish(msg::PacketsInterpreted{1, 256});
    REQUIRE(pump(h.bus, [&] { return h.packets.size() >= 4096 + 256; }));
    CHECK_FALSE(pump(h.bus, [&] { return h.packets.size() > 4096 + 256; }, 0.2));
    CHECK(h.packets.size() == 4096 + 256);

    // 작은 누적 값(늦게 온 옛 알림)은 무시한다.
    h.bus.publish(msg::PacketsInterpreted{1, 100});
    h.bus.publish(msg::PacketsInterpreted{1, 4352});
    REQUIRE(pump(h.bus, [&] { return !h.ended.empty(); }));
    CHECK(h.packets.size() == 5000);
    CHECK(h.ended.last().reason.empty());
    for (std::size_t i = 0; i < h.packets.size(); ++i)
        CHECK(h.packets.messages[i].frame == static_cast<std::int64_t>(i + 1));
}

// (앱으로서 설명) 역압으로 기다리던 캡처도 중지 명령으로 풀린다.
TEST_CASE("Stop command releases a capture waiting on the backlog", "[capture]") {
    Harness h;
    fs::path file = h.dir.path / "many.pcap";
    write_pcap(file, DLT_EN10MB, many_frames(4200));
    h.start("file:" + file.string());
    REQUIRE(pump(h.bus, [&] { return h.packets.size() >= 4096; }));
    h.bus.publish(msg::StopCapture{2});
    REQUIRE(pump(h.bus, [&] { return !h.ended.empty(); }));
    CHECK(h.ended.last().reason.empty());
    CHECK(h.packets.size() == 4096);
}

// (앱으로서 설명) 엔진이 없어도 adapter 의 stop() 이 기다리던 캡처를 풀어 종료가 멈추지 않는다.
TEST_CASE("Adapter stop releases a capture waiting on the backlog without the engine", "[capture]") {
    Harness h;
    fs::path file = h.dir.path / "many.pcap";
    write_pcap(file, DLT_EN10MB, many_frames(4200));
    h.start("file:" + file.string());
    REQUIRE(pump(h.bus, [&] { return h.packets.size() >= 4096; }));
    // 엔진(dispatch)이 멈춘 종료 중처럼 확인이 다시 오지 않아도 stop 이 기다림을 풀고 join 한다.
    h.adapter->stop();
    h.bus.dispatch();
    REQUIRE(h.ended.size() == 1);
    CHECK(h.ended.last().reason.empty());
}

// (앱으로서 설명) 새 캡처는 역압 카운트를 0 부터 다시 센다.
TEST_CASE("A new capture starts the backlog count from zero", "[capture]") {
    Harness h;
    fs::path first = h.dir.path / "first.pcap";
    write_pcap(first, DLT_EN10MB, many_frames(4200));
    h.start("file:" + first.string(), "", 1);
    REQUIRE(pump(h.bus, [&] { return h.packets.size() >= 4096; }));
    h.bus.publish(msg::StopCapture{2});
    REQUIRE(pump(h.bus, [&] { return h.ended.size() == 1; }));

    fs::path second = h.dir.path / "second.pcap";
    write_pcap(second, DLT_EN10MB, many_frames(4096));
    h.packets.clear();
    h.start("file:" + second.string(), "", 3);
    REQUIRE(pump(h.bus, [&] { return h.ended.size() == 2; }));
    CHECK(h.packets.size() == 4096);
    CHECK(h.packets.last().capture == 2);
}
