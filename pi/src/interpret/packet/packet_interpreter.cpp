/*
 * [파일 개요] packet_interpreter.cpp — 버스 메시지 ↔ MonitorDecoder 변환 구현
 *
 * (앱으로서 설명) 세 handler 가 전부다: on_started(새 캡처 → 새 디코더), on_packet(패킷 해석 + 서버 종료 감지),
 *   on_ended(남은 바이트 정리). 해석 결과는 publish_record 에서 msg::PacketEvent 로 바뀐다.
 *   PacketEvent 에는 두 형태가 함께 실린다: decoded(상태 계층용 타입 있는 struct, typed_event.cpp)와
 *   fields(Python 과 같은 전체 JSON, 진단·골든 비교용).
 */
#include "packet_interpreter.hpp"

#include <exception>
#include <utility>

#include "messages/storage.hpp"
#include "typed_event.hpp"

namespace pi::interpret {

namespace {

// kLogSource 는 이 계층이 보내는 LogLine 의 출처 이름입니다.
// 로그 창에서 어느 부품의 문구인지 알아보게 합니다.
constexpr const char* kLogSource = "interpret.packet";  // (언어/문법 설명) constexpr const char*: 컴파일 시점 상수 문자열 포인터. 문자열 리터럴은 프로그램 내내 살아 있다.

// kLiveSource 는 실시간 해석 레코드의 source 값입니다.
// Python 실시간 해석기의 출처 이름("pi-live")을 그대로 써서 기록을 비교할 수 있게 합니다.
constexpr const char* kLiveSource = "pi-live";

// kGamePort 는 게임 본 연결 서버 포트입니다.
// 이 포트에서 서버가 FIN/RST 를 보내면 게임 연결이 끊긴 것이라 자동 입력을 멈추게 알린다.
constexpr std::uint16_t kGamePort = 8000;

// kFinOrRst 는 TCP flags 의 FIN(0x01)|RST(0x04) 비트입니다.
// 둘 중 하나라도 서 있으면 연결이 닫히는 중으로 본다(Python packet.flags & 5).
constexpr std::uint8_t kFinOrRst = 0x05;

}  // namespace

/*
 * (개발지식을 위한 설명) 구독은 생성자에서만 한다(Bus 규칙: dispatch 시작 전에 handler 표를 다 만든다).
 * (언어/문법 설명) [this](const T& m) { ... } 람다는 this 포인터를 캡처해 멤버 함수를 부른다. 이 객체가 버스보다 먼저 사라지면 위험하므로
 *   App 이 수명을 관리한다.
 */
PacketInterpreter::PacketInterpreter(bus::Bus& bus, std::string lookup_path)
    : bus_(bus), lookup_(packet::GameLookup::load(lookup_path)) {
    if (lookup_.empty()) {
        bus_.publish(msg::LogLine{"이름표를 읽지 못해 이름 없이 해석합니다 · " + lookup_path, kLogSource});
    }
    bus_.subscribe<msg::CaptureStarted>([this](const msg::CaptureStarted& m) { on_started(m); });  // (언어/문법 설명) subscribe<타입>: 템플릿 인자로 어떤 메시지를 받을지 정한다. 버스는 typeid 로 handler 를 찾는다.
    bus_.subscribe<msg::CapturedPacket>([this](const msg::CapturedPacket& m) { on_packet(m); });
    bus_.subscribe<msg::CaptureEnded>([this](const msg::CaptureEnded& m) { on_ended(m); });
}

void PacketInterpreter::on_started(const msg::CaptureStarted& started) {
    capture_ = started.capture;
    failed_ = false;
    interpreted_ = 0;
    // (언어/문법 설명) make_unique 로 새 디코더를 만들어 대입하면 이전 디코더는 자동으로 소멸한다(unique_ptr 의 소유권 교체).
    decoder_ = std::make_unique<packet::MonitorDecoder>(
        started.server, kLiveSource, [this](packet::Record record) { publish_record(std::move(record)); }, lookup_,
        true);  // (앱으로서 설명) live=true: 실시간 모드. SYN 을 못 본 연결은 해석하지 않는다.
}

// (앱으로서 설명) 버스 메시지(CapturedPacket)를 디코더 입력(Packet)으로 옮겨 담고 feed 한다. 서버(8000)가 FIN/RST 를 보내면 ConnectionClosed 로 상태 계층에 '연결 종료'를 알린다.
void PacketInterpreter::on_packet(const msg::CapturedPacket& captured) {
    // 이전 캡처의 늦은 패킷은 해석하지도 세지도 않는다(캡처 adapter 가 새 캡처에서 세기를 새로 시작한다).
    if (!decoder_ || !capture_ || captured.capture != *capture_) {
        return;
    }
    // 해석 오류로 멈춘 캡처의 남은 패킷은 해석하지 않지만 처리한 것으로 센다(캡처 중지 전까지 역압이 걸리지 않게).
    if (failed_) {
        count_interpreted(captured.capture);
        return;
    }
    auto packet = std::make_shared<packet::Packet>();  // (개발지식을 위한 설명) payload 는 shared_ptr 이라 대입해도 바이트를 복사하지 않는다(캡처 스레드가 만든 버퍼를 공유).
    packet->capture = kLiveSource;
    packet->frame = captured.frame;
    packet->time_s = captured.time_wall;
    packet->captured_mono = captured.captured_mono;
    packet->src = captured.src;
    packet->dst = captured.dst;
    packet->sport = captured.sport;
    packet->dport = captured.dport;
    packet->proto = "TCP";
    packet->seq = captured.seq;
    packet->ack = captured.ack;
    packet->flags = captured.flags;
    packet->payload = captured.payload;
    try {
        decoder_->feed(std::shared_ptr<const packet::Packet>(std::move(packet)));  // (언어/문법 설명) shared_ptr<T> → shared_ptr<const T> 로 변환해 넘긴다. 이후 디코더는 이 패킷을 읽기만 한다.
        // 게임 서버(포트 8000)가 연결을 닫으면 해석 결과를 기다리지 않고 따로 알린다.
        if (captured.sport == kGamePort && (captured.flags & kFinOrRst)) {
            bus_.publish(msg::ConnectionClosed{captured.capture, captured.src, captured.sport, captured.dst,
                                               captured.dport});
        }
    } catch (const std::exception& error) {  // (앱으로서 설명) DecodeError 는 디코더 안에서 이미 잡혔다. 여기까지 온 예외는 "디코더 상태가 깨졌을 수 있음"이라 캡처를 멈추게 한다(fail).
        fail(error.what());
    }
    count_interpreted(captured.capture);
}

// (개발지식을 위한 설명) 매 패킷마다 확인을 보내면 버스 부하가 두 배가 된다. kPacketsInterpretedEvery(256)개마다 누적 수를 보내 부하를 1/256 로 줄인다.
void PacketInterpreter::count_interpreted(std::uint64_t capture) {
    ++interpreted_;
    if (interpreted_ % msg::kPacketsInterpretedEvery == 0) {
        bus_.publish(msg::PacketsInterpreted{capture, interpreted_});
    }
}

void PacketInterpreter::on_ended(const msg::CaptureEnded& ended) {
    if (!decoder_ || !capture_ || ended.capture != *capture_) {
        return;
    }
    try {
        // 끝까지 오지 않은 메시지를 unknown 조각 레코드로 흘려보낸다.
        decoder_->finish();
    } catch (const std::exception& error) {
        bus_.publish(msg::LogLine{std::string("패킷 해석 오류 · ") + error.what(), kLogSource});
    }
    decoder_.reset();
    capture_.reset();
}

void PacketInterpreter::fail(const std::string& error) {
    // 디코더 상태가 깨졌을 수 있어 이후 패킷은 해석하지 않고 캡처를 멈추게 한다.
    failed_ = true;
    bus_.publish(msg::LogLine{"패킷 해석 오류 · " + error, kLogSource});
    bus_.publish(msg::PacketDecodeFailed{*capture_, error});
}

// (앱으로서 설명) 디코더 Record → 계약 메시지 msg::PacketEvent 변환. meta 는 출처 정보(방향·포트·세션·시각), kind/decoded/fields 는 의미다.
void PacketInterpreter::publish_record(packet::Record record) {
    msg::PacketEvent event;
    msg::RecordMeta& meta = event.meta;
    meta.capture = capture_.value_or(0);  // (언어/문법 설명) optional::value_or(기본값): 값이 없으면 기본값을 돌려준다.
    meta.direction = record.key.direction;
    meta.server_port = record.key.port;
    meta.src = record.key.src;
    meta.sport = record.key.sport;
    meta.dst = record.key.dst;
    meta.dport = record.key.dport;
    meta.session = record.session;
    meta.unix_s = record.packet->time_s;
    meta.captured_mono = record.packet->captured_mono;
    // 계약의 opcode 는 16비트다. raw[3:7] 이 0xFFFF 를 넘는 값(실제로는 관찰되지 않음)은 표시하지 않는다.
    if (record.opcode && *record.opcode <= 0xFFFF) {
        meta.opcode = static_cast<std::uint16_t>(*record.opcode);
    }
    meta.status = record.status;
    meta.raw = msg::make_bytes(std::move(record.raw));
    if (record.unit == "message" && record.decoded) {
        event.kind = record.decoded->value("kind", std::string());
        event.decoded = packet::to_decoded(event.kind, *record.decoded);
        event.fields = std::move(*record.decoded);
    } else {
        // TCP 조각은 Python 레코드에 decoded 가 없다. kind 로 구분하고 fields 에 사유만 담는다.
        event.kind = "tcp_fragment";
        event.decoded = msg::OtherKind{};
        event.fields = msg::Json{{"unit", "tcp_fragment"}, {"reason", record.reason.value_or("")}};
    }
    bus_.publish(std::move(event));
}

}  // namespace pi::interpret
