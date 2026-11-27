/*
 * [파일 개요] monitor_decoder.hpp — 패킷 해석의 심장: TCP 재조립 + 메시지 자르기 + 해석 호출
 *
 * (앱으로서 설명) 데이터 흐름에서의 위치:
 *   [캡처 스레드] libpcap → CapturedPacket ─(버스)→ [엔진 스레드] PacketInterpreter::on_packet
 *     → MonitorDecoder::feed(Packet) → push(순서 맞추기) → drain(메시지 자르기) → decode(opcode 해석)
 *     → PacketEvidence/PlayerIdentity(앞뒤 대조) → Record → emit 콜백 → PacketEvent(버스) → 상태 계층
 *   즉 "TCP 바이트 흐름"을 "게임 메시지 하나하나의 의미"로 바꾸는 단 하나의 장소다.
 *
 * (개발지식을 위한 설명) 왜 재조립이 필요한가: TCP 는 바이트 스트림이라 게임 메시지 경계와 패킷 경계가 일치하지 않는다.
 *   메시지 하나가 두 패킷에 나뉘거나, 한 패킷에 메시지 여러 개가 붙어 올 수 있고, 패킷 순서가 뒤바뀌거나 재전송될 수도 있다.
 *   그래서 (1) seq 번호로 바이트를 원래 순서대로 이어 붙이고(reassembly), (2) 앞 2바이트 길이 헤더로 메시지를 잘라낸다
 *   (length-prefixed framing). 이 클래스는 버스를 모르는 순수 클래스라 테스트·오프라인 도구에서도 그대로 쓴다
 *   (결과를 콜백 emit 으로 내보내는 "의존성 역전" 설계).
 */
// TCP 세그먼트를 연결별로 재조립해 게임 메시지 레코드로 바꾸는 디코더입니다(Python packet_monitor_core.MonitorDecoder).
// 버스를 모르는 순수 클래스로 두어(결과는 콜백), 해석 계층(PacketInterpreter)·오프라인 도구(decode_pcap)·테스트가 같은 코드를 쓴다.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "bytes.hpp"
#include "evidence.hpp"
#include "game_lookup.hpp"
#include "messages/common.hpp"
#include "messages/packet.hpp"

namespace pi::interpret::packet {

// Packet 은 캡처한 IP 프레임 하나입니다(Python gersang_pcap_offline_decoder.Packet).
// 실시간 캡처(CapturedPacket)와 pcapng 파일이 같은 형태로 디코더에 들어오게 합니다.
// seq/ack 는 원래 32비트 값, flags 는 TCP flags 바이트. UDP 는 seq·ack·flags 가 0 이다.
/*
 * (앱으로서 설명) 디코더의 입력 단위. 실시간(CapturedPacket 에서 PacketInterpreter 가 변환)이든 파일(read_pcapng)이든 이 모양으로 들어온다.
 * (언어/문법 설명) struct 는 기본 접근 권한이 public 인 class 다. 각 멤버의 = 0 같은 기본값 덕분에 Packet p; 만 해도 안전한 초기 상태가 된다.
 */
struct Packet {
    std::string capture;          // 출처 이름(파일 stem 또는 "live")
    std::int64_t frame = 0;
    double time_s = 0;            // 캡처 epoch 초
    double captured_mono = 0;     // 같은 순간의 steady 초(실시간 캡처만, 파일은 0)
    std::string src;
    std::string dst;
    std::uint16_t sport = 0;
    std::uint16_t dport = 0;
    std::string proto = "TCP";
    std::uint32_t seq = 0;
    std::uint32_t ack = 0;
    std::uint8_t flags = 0;
    // (개발지식을 위한 설명) msg::Bytes = shared_ptr<const vector<uint8_t>>. 같은 바이트를 캡처·해석·저장이 복사 없이 함께 쓴다(참조 카운트).
    msg::Bytes payload;           // 비어 있으면 nullptr 일 수 있다

    // data 는 payload 를 바이트 조각으로 돌려줍니다(nullptr 이면 빈 조각).
    // payload 를 공유 포인터로 들고 있어 매번 null 검사를 하지 않으려고 둡니다.
    ByteView data() const { return payload ? ByteView(*payload) : ByteView(); }  // (언어/문법 설명) shared_ptr 은 bool 로 쓰면 "가리키는 게 있나"가 된다. *payload 로 vector 를 꺼내 span 으로 감싼다.
};

// StreamKey 는 한 방향 TCP 흐름의 키(방향, 서버 포트, 출발 주소·포트, 도착 주소·포트)입니다.
// 연결마다 재조립 상태를 따로 두고, C2S 메시지를 같은 연결의 S2C 스트림과 이으려고 씁니다.
/*
 * (개발지식을 위한 설명) TCP 연결은 (출발IP, 출발포트, 도착IP, 도착포트) 4-튜플로 식별된다. 여기서는 방향까지 넣어
 *   "한 연결의 한 방향 흐름"을 키로 삼는다. S2C(서버→클라이언트)와 C2S 는 각각 독립된 바이트 스트림이라 따로 재조립한다.
 */
struct StreamKey {
    msg::Direction direction = msg::Direction::S2C;
    std::uint16_t port = 0;
    std::string src;
    std::uint16_t sport = 0;
    std::string dst;
    std::uint16_t dport = 0;

    // operator< 는 std::map 키로 쓰기 위한 사전순 비교입니다.
    // 순서 자체에는 의미가 없다(출력 순서는 MonitorDecoder 가 따로 기억한다).
    // (언어/문법 설명) std::map 은 키를 정렬해 저장하므로 operator< 가 필요하다. std::tie 로 여러 필드를 tuple 로 묶으면 사전순 비교가 한 줄로 된다.
    bool operator<(const StreamKey& other) const {
        return std::tie(direction, port, src, sport, dst, dport) <
               std::tie(other.direction, other.port, other.src, other.sport, other.dst, other.dport);
    }
};

// Record 는 디코더가 내보내는 레코드 하나입니다(Python record() 가 만든 gersang.monitor/1 dict).
// 메시지(unit=message)이거나 해석하지 못한 TCP 조각(unit=tcp_fragment)이다.
/*
 * (앱으로서 설명) 디코더의 출력 단위. PacketInterpreter::publish_record 가 이것을 msg::PacketEvent 로 바꿔 버스에 싣는다.
 *   decoded 는 decode() 가 만든 JSON({"kind": "...", ...}) 이고, status 로 해석 완성도를 표시한다.
 * (언어/문법 설명) std::optional<T> 는 "값이 있을 수도 없을 수도 있음"을 타입으로 표현한다(Python 의 None 대응).
 *   if (record.opcode) 로 있는지 보고 *record.opcode 로 값을 꺼낸다.
 */
struct Record {
    std::string source;
    // (언어/문법 설명) shared_ptr<const Packet>: 여러 Record·재조립 대기열이 같은 Packet 을 공유하고, 마지막 소유자가 사라질 때 해제된다.
    std::shared_ptr<const Packet> packet;   // 첫 바이트가 들어 있던 패킷(시각·프레임 번호의 기준)
    StreamKey key;
    std::int64_t session = 0;
    bool anchored = false;                  // SYN 부터 봤는지(boundary)
    std::int64_t seq = 0;                   // 펼친 seq. 출력은 tcp_seq() 로 32비트로 감는다.
    ByteVec raw;
    std::string status;                     // decoded | partial | unknown
    std::string unit;                       // message | tcp_fragment
    std::optional<std::string> reason;      // tcp_fragment 일 때만
    std::optional<std::uint32_t> opcode;    // message 이고 S2C 8000 일 때만
    std::optional<Json> decoded;            // message 일 때만

    // tcp_seq 는 seq % 2^32 입니다(Python 의 음이 아닌 나머지).
    // 펼친 seq 가 음수가 될 수 있어(첫 seq 가 0 근처일 때 앞쪽 재전송) 부호를 고려해 감습니다.
    std::uint32_t tcp_seq() const;
};

// local_time 은 epoch 초를 로컬 시간대 ISO8601(밀리초) 문자열로 바꿉니다(Python local_time).
// 마이크로초를 짝수 반올림한 뒤 밀리초로 자르는 Python datetime 의 규칙을 그대로 따른다(예: 2026-01-01T09:00:00.123+09:00).
std::string local_time(double epoch);

// record_to_json 은 Record 를 Python record dict 와 같은 키·값의 JSON 으로 바꿉니다.
// 오프라인 도구의 JSONL 출력과 골든 비교가 이 형태를 쓴다. time 은 local_time(첫 패킷 시각).
Json record_to_json(const Record& record);

// MonitorDecoder 는 Packet 을 받아 연결별로 TCP 를 재조립하고 메시지마다 해석 레코드를 emit 으로 넘깁니다.
// 캡처와 상태 계층 사이에서 바이트 흐름을 메시지 단위로 바꾸는 유일한 곳이다. feed·finish 를 한 스레드에서만 부른다(락 없음).
// 해석 실패(DecodeError)는 decode_error 레코드가 되고, 그 밖의 예외는 feed 밖으로 나간다(호출자가 캡처를 멈춘다).
/*
 * (앱으로서 설명) 캡처 한 번(CaptureStarted ~ CaptureEnded)마다 PacketInterpreter 가 새로 하나 만든다. 엔진 스레드에서만 호출된다.
 * (개발지식을 위한 설명) 내부 구조:
 *   streams_ — StreamKey → Stream(재조립 상태). stream_order_ — 처음 본 순서(finish 때 그 순서로 flush).
 *   Stream::buffer — 순서가 맞춰진 아직 메시지로 자르지 못한 바이트. pending — seq 가 앞서 도착해 기다리는 세그먼트.
 *   Stream::origins — buffer 의 각 바이트 구간이 어느 패킷·seq 에서 왔는지(레코드 시각·seq 를 정확히 남기려고).
 *   live 모드에서 SYN(연결 시작)을 못 본 흐름은 메시지 경계를 확신할 수 없어 해석하지 않는다(중간부터 잘못 자르면 쓰레기 해석이 된다).
 *   → 앱을 켠 뒤 게임에 "재접속"해야 하는 이유가 이것이다.
 */
class MonitorDecoder {
public:
    using Emit = std::function<void(Record)>;  // (언어/문법 설명) std::function<반환(인자)> 는 람다·함수 포인터 등 "호출할 수 있는 것"을 담는 타입. 결과를 받을 곳을 호출자가 정한다.

    // MonitorDecoder 는 서버 주소 필터·출처 이름·emit 콜백·이름표를 받습니다.
    // live=true 이면 SYN 을 못 본 연결은 메시지 경계를 알 수 없어 해석하지 않고 조각으로만 기록한다(실시간 오판 방지).
    // server 가 비어 있으면 포트만으로 방향을 가른다. lookup 은 디코더보다 오래 살아야 한다.
    MonitorDecoder(std::string server, std::string source, Emit emit, const GameLookup& lookup, bool live = false);

    // feed 는 캡처한 Packet 하나를 해당 방향의 스트림에 넣고 재조립을 진행합니다.
    // 같은 키에 seq 가 다른 SYN 이 오면 새 연결로 보고 이전 흐름을 flush 하고, RST 를 보면 남은 것을 flush 한다(FIN 은 다루지 않는다).
    void feed(const Packet& packet);

    // feed 는 이미 공유 포인터로 가진 Packet 을 복사 없이 넣습니다.
    // 재조립 대기열이 패킷을 들고 있어야 해서 공유 포인터로 받는다.
    void feed(std::shared_ptr<const Packet> packet);

    // finish 는 캡처가 끝났을 때 모든 연결에 남은 바이트를 조각으로 기록합니다.
    // 끝까지 오지 않은 메시지나 누락 뒤 대기 세그먼트를 조용히 잃지 않기 위해서다(연결이 처음 보인 순서대로).
    void finish();

private:
    using PacketPtr = std::shared_ptr<const Packet>;

    // Origin 은 버퍼 바이트가 온 (패킷, 시작 seq, 길이) 입니다.
    // 메시지의 첫 바이트가 어느 패킷·seq 에서 왔는지 레코드에 남기려고 버퍼와 함께 소비한다.
    struct Origin {
        PacketPtr packet;
        std::int64_t start = 0;
        std::size_t size = 0;
    };

    // Stream 은 한 방향 TCP 흐름의 재조립 상태입니다(Python Stream).
    // next_seq 는 32비트를 넘어 계속 증가하는 펼친 값이고, bad_reason 이 서면 이후 조각은 해석 없이 기록한다.
    // (언어/문법 설명) 클래스 안에 선언한 중첩 struct. private 영역이라 밖에서는 MonitorDecoder::Stream 을 쓸 수 없다.
    struct Stream {
        std::int64_t session = 0;
        bool anchored = false;
        std::optional<std::int64_t> next_seq;
        std::optional<std::string> bad_reason;
        ByteVec buffer;
        std::deque<Origin> origins;
        std::map<std::int64_t, PacketPtr> pending;  // (개발지식을 위한 설명) seq → 세그먼트. std::map 은 키 순으로 정렬되므로 begin() 이 항상 가장 앞 seq 다(순서 맞추기에 딱 맞는 자료구조).
        std::optional<std::uint32_t> syn_seq;
        std::optional<std::uint32_t> player_id;
        PacketEvidence evidence;  // (앱으로서 설명) 이 흐름에서 본 앞 메시지들의 기억(전투 거절 판정 등). evidence.hpp 참고.
    };

    // record 는 메시지나 TCP 조각 하나를 Record 로 만들어 emit 합니다.
    // 모든 출력의 필드 구성을 한 곳에서 맞추려는 것이다(seq 는 펼친 값, 출력 때 32비트로 감는다).
    void record(const StreamKey& key, const Stream& stream, const PacketPtr& packet, ByteVec raw, std::int64_t seq,
                std::string status, std::string unit, std::optional<std::string> reason = std::nullopt,
                std::optional<std::uint32_t> opcode = std::nullopt, std::optional<Json> decoded = std::nullopt);

    // drain 은 버퍼 앞에서 완성된 메시지를 길이 헤더로 잘라내 해석·교차 확인·기록을 합니다.
    // TCP 는 메시지 경계를 모르므로 앞 2바이트 길이(LE)로 자른다. S2C 8000 은 7바이트 헤더(raw[2]==0)를 요구하고,
    // 헤더가 맞지 않으면 경계를 잃은 것이라 bad_reason 을 세우고 남은 바이트를 조각으로 흘려보낸다.
    void drain(const StreamKey& key, Stream& stream);

    // flush 는 버퍼와 대기 중인 세그먼트를 해석 없이 tcp_fragment 로 기록하고 비웁니다.
    // 재조립을 이어 갈 수 없을 때(리셋·누락·충돌·종료)에도 받은 바이트를 잃지 않고 남기기 위해서다.
    void flush(const StreamKey& key, Stream& stream, const std::string& reason);

    // push 는 세그먼트를 seq 순서로 맞춰 버퍼에 이어 붙이고, 이어진 만큼 drain 합니다.
    // 재전송·순서 뒤바뀜·겹침을 처리하려고 앞이 빈 세그먼트는 pending 에 두고, 같은 seq 의 내용이 다르면 재조립을 포기한다.
    void push(const StreamKey& key, Stream& stream, const PacketPtr& packet, std::int64_t seq);

    std::string server_;
    std::string source_;
    Emit emit_;
    const GameLookup& lookup_;  // (언어/문법 설명) 참조 멤버: 생성 때 정해지고 바꿀 수 없다. 이 객체보다 lookup 원본이 오래 살아야 한다(PacketInterpreter 가 소유).
    bool live_ = false;
    std::map<StreamKey, std::unique_ptr<Stream>> streams_;  // (언어/문법 설명) unique_ptr 은 단독 소유 포인터. Stream 을 힙에 두어 map 이 재배치되어도 Stream& 참조가 유효하게 한다.
    std::vector<StreamKey> stream_order_;
    BattleExperience battle_experience_;
    PlayerIdentity identity_;
    std::int64_t session_count_ = 0;
};

}  // namespace pi::interpret::packet
