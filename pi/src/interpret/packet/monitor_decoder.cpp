/*
 * [파일 개요] monitor_decoder.cpp — TCP 재조립·메시지 자르기 구현
 *
 * (앱으로서 설명) 읽는 순서 추천: feed(입구: 방향 판정·새 연결) → push(seq 순서 맞추기) → drain(길이로 자르고 decode 호출)
 *   → flush(포기·종료 시 남은 바이트 기록) → finish. record_to_json 은 오프라인 도구·골든 비교용 출력 형식이다.
 *
 * (개발지식을 위한 설명) 핵심 알고리즘 세 가지:
 *   1) 방향 판정: 출발 포트가 8000/4011 이면 서버→클라이언트(S2C), 도착 포트가 그렇다면 C2S.
 *   2) seq 펼치기(unwrap): TCP seq 는 32비트라 4GB 마다 0 으로 감긴다. 기대 위치(next_seq) 기준 ±2^31 범위로 해석해
 *      int64 의 "계속 증가하는 값"으로 바꾸면 감김을 신경 쓰지 않고 비교할 수 있다.
 *   3) 길이 헤더 프레이밍: 버퍼 앞 2바이트(LE)가 메시지 전체 길이. 버퍼에 그만큼 쌓이면 잘라서 해석한다.
 */
#include "monitor_decoder.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <utility>

#include "decode.hpp"

namespace pi::interpret::packet {

namespace {

// kGamePort 는 게임 본 연결 포트이고 kAuxPort 는 말하기·보조 연결 포트입니다(Python PORTS).
// 방향(S2C/C2S)을 가를 때 이 두 포트로 서버 쪽을 알아본다.
constexpr std::uint16_t kGamePort = 8000;
constexpr std::uint16_t kAuxPort = 4011;

// kMaxPending 은 앞이 비어 기다리는 세그먼트 수의 상한입니다.
// 넘으면 누락으로 보고 재조립을 포기한다(메모리 상한, Python 과 같은 1024).
constexpr std::size_t kMaxPending = 1024;

// kSeqModulus 는 TCP seq 공간(2^32)입니다.
// 펼친 seq 를 감고 펼치는 계산에 씁니다.
constexpr std::int64_t kSeqModulus = std::int64_t{1} << 32;  // (언어/문법 설명) std::int64_t{1} 로 64비트 1 을 만든 뒤 32비트 밀어야 한다. 그냥 1 << 32 는 int(32비트)에서 미정의 동작이다.

// is_server_port 는 포트가 게임 서버 포트인지 봅니다.
// feed 가 출발·도착 포트로 방향을 정하는 데 씁니다.
bool is_server_port(std::uint16_t port) { return port == kGamePort || port == kAuxPort; }

// py_mod 는 Python 의 a % m(결과가 항상 0 이상)입니다.
// C++ % 는 음수에서 음수를 돌려주므로 seq 펼치기·감기에 그대로 쓰면 결과가 달라진다.
// (언어/문법 설명) C++ 의 % 는 0 쪽으로 자르는 나눗셈의 나머지라 -1 % 5 == -1. Python 은 4. 음수면 m 을 더해 맞춘다.
std::int64_t py_mod(std::int64_t a, std::int64_t m) {
    std::int64_t r = a % m;
    return r < 0 ? r + m : r;
}

// round_half_even 은 CPython _PyTime_RoundHalfEven 입니다.
// datetime.fromtimestamp 가 마이크로초를 이 방식으로 반올림하므로 같은 시각 문자열을 내려고 둡니다.
// (개발지식을 위한 설명) 은행가 반올림(round half to even): 정확히 .5 이면 짝수 쪽으로. 2.5→2, 3.5→4. 누적 편향이 적어 Python·IEEE 기본 규칙이다.
double round_half_even(double x) {
    double rounded = std::round(x);
    if (std::fabs(x - rounded) == 0.5) {
        rounded = 2.0 * std::round(x / 2.0);
    }
    return rounded;
}

}  // namespace

std::uint32_t Record::tcp_seq() const { return static_cast<std::uint32_t>(py_mod(seq, kSeqModulus)); }

/*
 * (개발지식을 위한 설명) epoch 초(1970-01-01 UTC 부터 흐른 초)를 로컬 시간대 문자열로 바꾼다.
 *   modf 로 정수·소수부를 나누고, localtime_r(스레드 안전 버전)으로 연월일시를 얻으며, tm_gmtoff 로 UTC 와의 차이(+09:00)를 붙인다.
 */
std::string local_time(double epoch) {
    double whole = 0;
    double fraction = std::modf(epoch, &whole) * 1e6;
    fraction = round_half_even(fraction);
    if (fraction >= 1e6) {
        fraction -= 1e6;
        whole += 1.0;
    } else if (fraction < 0) {
        fraction += 1e6;
        whole -= 1.0;
    }
    std::time_t seconds = static_cast<std::time_t>(whole);
    int micros = static_cast<int>(fraction);
    std::tm tm{};  // (언어/문법 설명) {} 로 C 구조체의 모든 필드를 0 으로 초기화한다.
    localtime_r(&seconds, &tm);
    long offset = tm.tm_gmtoff;
    char sign = offset < 0 ? '-' : '+';
    long magnitude = std::labs(offset);
    char text[64];
    int length = std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d.%03d%c%02ld:%02ld",
                               tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                               micros / 1000, sign, magnitude / 3600, (magnitude % 3600) / 60);
    std::string result(text, static_cast<std::size_t>(length));
    if (magnitude % 60) {
        std::snprintf(text, sizeof(text), ":%02ld", magnitude % 60);
        result += text;
    }
    return result;
}

// (언어/문법 설명) nlohmann::json 은 {{"키", 값}, ...} 중괄호 목록으로 객체를 만들 수 있다. 값 타입(문자열·정수·실수)은 자동 변환된다.
Json record_to_json(const Record& record) {
    Json out{{"schema", "gersang.monitor/1"},
             {"source", record.source},
             {"time", local_time(record.packet->time_s)},
             {"unix_s", record.packet->time_s},
             {"frame_first_byte", record.packet->frame},
             {"direction", record.key.direction == msg::Direction::S2C ? "S2C" : "C2S"},
             {"server_port", record.key.port},
             {"src", record.key.src},
             {"sport", record.key.sport},
             {"dst", record.key.dst},
             {"dport", record.key.dport},
             {"session", record.session},
             {"tcp_seq", record.tcp_seq()},
             {"boundary", record.anchored ? "syn" : "capture_start_candidate"},
             {"length", record.raw.size()},
             {"raw_hex", to_hex(record.raw)},
             {"status", record.status},
             {"unit", record.unit}};
    if (record.unit == "message") {
        if (record.opcode) {
            char text[16];
            std::snprintf(text, sizeof(text), "0x%04X", *record.opcode);
            out["opcode"] = text;
        } else {
            out["opcode"] = nullptr;
        }
        out["decoded"] = record.decoded ? *record.decoded : Json();
    } else {
        out["reason"] = record.reason ? Json(*record.reason) : Json();
    }
    return out;
}

// (언어/문법 설명) 값으로 받아 std::move 로 멤버에 옮기는 "sink 인자" 관용구. 호출자가 임시값을 넘기면 복사가 0 번이다. 콜론 뒤는 멤버 초기화 목록.
MonitorDecoder::MonitorDecoder(std::string server, std::string source, Emit emit, const GameLookup& lookup, bool live)
    : server_(std::move(server)), source_(std::move(source)), emit_(std::move(emit)), lookup_(lookup), live_(live) {}

void MonitorDecoder::record(const StreamKey& key, const Stream& stream, const PacketPtr& packet, ByteVec raw,
                            std::int64_t seq, std::string status, std::string unit, std::optional<std::string> reason,
                            std::optional<std::uint32_t> opcode, std::optional<Json> decoded) {
    Record out;
    out.source = source_;
    out.packet = packet;
    out.key = key;
    out.session = stream.session;
    out.anchored = stream.anchored;
    out.seq = seq;
    out.raw = std::move(raw);
    out.status = std::move(status);
    out.unit = std::move(unit);
    out.reason = std::move(reason);
    out.opcode = opcode;
    out.decoded = std::move(decoded);
    emit_(std::move(out));
}

/*
 * (앱으로서 설명) 버퍼에서 완성된 메시지를 하나씩 꺼내 decode → (S2C 8000 이면) evidence.observe_server → 경험치 추적 →
 *   본캐 id 갱신 → record(emit) 한다. stream.player_id 는 0x061B(본캐 id) 등으로 알게 되고, 이후 decode 가 본캐 레코드를 고를 때 쓴다.
 * (개발지식을 위한 설명) 메시지 헤더 형식:
 *   S2C 8000: [길이 2B LE][0x00][opcode 4B LE][본문...] = 7바이트 헤더.  그 외(C2S·4011): [길이 2B][본문...].
 *   헤더가 이상하면(길이 < 헤더, raw[2] != 0) 경계를 잃은 것 → 이후 바이트는 의미를 알 수 없으므로 bad_reason 을 세우고 조각으로만 남긴다.
 */
void MonitorDecoder::drain(const StreamKey& key, Stream& stream) {
    const bool s2c_game = key.direction == msg::Direction::S2C && key.port == kGamePort;
    const std::size_t header = s2c_game ? 7 : 2;
    while (stream.buffer.size() >= header) {
        PacketPtr packet = stream.origins.front().packet;
        std::int64_t seq = stream.origins.front().start;
        std::size_t length = stream.buffer[0] | stream.buffer[1] << 8;  // (개발지식을 위한 설명) 2바이트 리틀 엔디언 길이: 하위 바이트 | 상위 바이트<<8.
        if (length < header || (header == 7 && stream.buffer[2] != 0)) {
            stream.bad_reason = "메시지 헤더 불일치";
            flush(key, stream, *stream.bad_reason);
            return;
        }
        // 메시지가 아직 다 오지 않았다. 다음 세그먼트를 기다린다.
        if (length > stream.buffer.size()) {
            return;
        }
        ByteVec raw(stream.buffer.begin(), stream.buffer.begin() + static_cast<std::ptrdiff_t>(length));  // (언어/문법 설명) vector(반복자 시작, 끝) 생성자로 앞 length 바이트를 복사한다. 반복자 덧셈은 부호 있는 ptrdiff_t 를 받으므로 캐스트한다.
        stream.buffer.erase(stream.buffer.begin(), stream.buffer.begin() + static_cast<std::ptrdiff_t>(length));  // (개발지식을 위한 설명) vector 앞을 지우면 뒤 원소를 모두 당기므로 O(n) 이다. 버퍼가 보통 작아 단순함을 택한 것.
        // 메시지 길이만큼 origins 에서 소비해, 다음 메시지의 첫 바이트가 어느 패킷·seq 에서 왔는지 맞춘다.
        std::size_t remaining = length;
        while (remaining) {
            Origin& origin = stream.origins.front();
            if (remaining < origin.size) {
                origin.start += static_cast<std::int64_t>(remaining);
                origin.size -= remaining;
                break;
            }
            remaining -= origin.size;
            stream.origins.pop_front();
        }
        std::optional<std::uint32_t> opcode;
        if (header == 7) {
            opcode = static_cast<std::uint32_t>(le(sub(raw, 3, 7)));
        }
        Json decoded;
        std::string status;
        try {  // (언어/문법 설명) try/catch: 블록 안에서 던져진 예외 중 catch 에 적은 타입(DecodeError)만 여기서 잡고, 다른 예외는 호출자(PacketInterpreter)로 그대로 올라간다.
            DecodeOutput result = decode(raw, key.direction, key.port, stream.player_id, lookup_);
            // 기록하지 않기로 한 메시지(무시 opcode, keepalive).
            if (!result.result) {  // (언어/문법 설명) continue 는 while 의 다음 반복으로 건너뛴다(이 메시지는 기록하지 않음).
                continue;
            }
            decoded = std::move(*result.result);
            // (앱으로서 설명) (서버 IP, 클라이언트 IP) 쌍. PlayerIdentity 가 같은 PC 의 게임 연결과 4011 연결을 이을 때 쓴다.
            std::pair<std::string, std::string> peers =
                key.direction == msg::Direction::S2C ? std::make_pair(key.src, key.dst) : std::make_pair(key.dst, key.src);
            identity_.observe(stream.session, key.direction, peers, packet->time_s, decoded);
            const std::string kind = decoded["kind"].get<std::string>();
            if (s2c_game) {
                stream.evidence.observe_server(raw, decoded, packet->time_s,
                                               static_cast<std::uint32_t>(py_mod(seq, kSeqModulus)));
            } else if (key.port == kGamePort &&
                       (kind == "battle_start_request_candidate" || kind == "battle_return_request_candidate" ||
                        kind == "client_battle_records_candidate")) {
                // 전투 요청·복귀·공격 기록은 C2S 이지만 판단은 S2C 쪽 evidence 가 하므로 반대 방향 스트림을 찾아 넘긴다.
                auto server = streams_.find(
                    StreamKey{msg::Direction::S2C, key.port, key.dst, key.dport, key.src, key.sport});
                if (server != streams_.end()) {
                    server->second->evidence.observe_client(decoded, packet->time_s);
                }
            }
            track_battle_experience(battle_experience_, stream.session, decoded);
            const std::string final_kind = decoded["kind"].get<std::string>();
            if (final_kind == "player_id_candidate") {
                stream.player_id = decoded["entity_id"].get<std::uint32_t>();
            } else if (decoded.contains("player_id_by_name") && !stream.player_id) {
                stream.player_id = decoded["player_id_by_name"].get<std::uint32_t>();
            } else if (final_kind == "character_selection_candidate") {
                stream.player_id.reset();
            }
            // (언어/문법 설명) 삼항 연산자 중첩: unknown 이면 unknown, 아니면 complete 필드로 decoded/partial. value(키, 기본값)은 키가 없을 때 기본값을 준다.
            status = final_kind == "unknown" ? "unknown" : decoded.value("complete", false) ? "decoded" : "partial";
        } catch (const DecodeError& error) {  // (언어/문법 설명) 예외는 const 참조로 잡는 것이 관례(복사·슬라이싱 방지).
            // 구조가 맞지 않은 메시지도 버리지 않고 원본 바이트와 오류를 기록한다. 다른 예외는 호출자로 올라간다.
            decoded = Json{{"kind", "decode_error"}, {"error", error.what()}};
            status = "unknown";
        }
        record(key, stream, packet, std::move(raw), seq, std::move(status), "message", std::nullopt, opcode,
               std::move(decoded));
    }
}

// (앱으로서 설명) 해석을 포기한 바이트도 버리지 않고 tcp_fragment 레코드(사유 포함)로 남겨 진단에 쓸 수 있게 한다.
void MonitorDecoder::flush(const StreamKey& key, Stream& stream, const std::string& reason) {
    if (!stream.buffer.empty()) {
        const Origin& origin = stream.origins.front();
        record(key, stream, origin.packet, stream.buffer, origin.start, "unknown", "tcp_fragment", reason);
        stream.buffer.clear();
        stream.origins.clear();
    }
    for (const auto& [seq, packet] : stream.pending) {  // (언어/문법 설명) 구조적 바인딩(C++17): map 의 pair 원소를 [키, 값] 두 이름으로 풀어 받는다.
        ByteView data = packet->data();
        record(key, stream, packet, ByteVec(data.begin(), data.end()), seq, "unknown", "tcp_fragment", reason);
    }
    stream.pending.clear();
}

// (언어/문법 설명) make_shared 는 객체와 참조 카운트를 한 번에 할당하는 shared_ptr 생성 함수. 여기서는 Packet 을 복사해 공유 포인터로 만든다.
void MonitorDecoder::feed(const Packet& packet) { feed(std::make_shared<const Packet>(packet)); }

/*
 * (개발지식을 위한 설명) 새 연결 판단: 처음 보는 키이거나, SYN 인데 기억한 SYN seq 와 다르면(같은 포트 재사용) 새 Stream 을 만든다.
 *   session 은 새 흐름마다 1씩 오르는 번호로, 상태 계층이 "재접속"을 알아채는 기준이 된다.
 *   RST(flags & 4) 를 보면 남은 바이트를 flush 하고 그 흐름은 더 이상 해석하지 않는다.
 */
void MonitorDecoder::feed(std::shared_ptr<const Packet> packet) {
    if (packet->proto != "TCP") {
        return;
    }
    bool inbound = is_server_port(packet->sport) && (server_.empty() || packet->src == server_);
    bool outbound = is_server_port(packet->dport) && (server_.empty() || packet->dst == server_);
    // 양쪽 다 서버처럼 보이거나 둘 다 아니면 방향을 정할 수 없어 버린다.
    if (inbound == outbound) {
        return;
    }
    StreamKey key{inbound ? msg::Direction::S2C : msg::Direction::C2S, inbound ? packet->sport : packet->dport,
                  packet->src, packet->sport, packet->dst, packet->dport};
    bool syn = packet->flags & 2;  // (개발지식을 위한 설명) TCP flags 비트 0x02 = SYN(연결 시작). 정수 → bool 암묵 변환(0 이 아니면 true).
    auto it = streams_.find(key);
    // 같은 seq 의 SYN 은 재전송이라 기존 스트림을 그대로 쓴다.
    if (it == streams_.end() || (syn && (!it->second->syn_seq || packet->seq != *it->second->syn_seq))) {
        if (it != streams_.end()) {
            flush(key, *it->second, "새 TCP 연결 시작");
        } else {
            stream_order_.push_back(key);
        }
        auto stream = std::make_unique<Stream>();
        stream->session = ++session_count_;
        stream->anchored = syn;
        if (syn) {
            stream->syn_seq = packet->seq;
            stream->next_seq = static_cast<std::int64_t>(packet->seq) + 1;
        } else if (live_) {
            stream->bad_reason = "연결 시작 미포착";
        }
        streams_[key] = std::move(stream);
        it = streams_.find(key);
    }
    Stream& stream = *it->second;
    if (!packet->data().empty()) {
        // SYN 은 seq 하나를 차지하므로 SYN 에 실린 데이터는 seq+1 부터다.
        push(key, stream, packet, static_cast<std::int64_t>(packet->seq) + (syn ? 1 : 0));
    }
    if (packet->flags & 4) {
        flush(key, stream, "TCP 연결 리셋");
        stream.bad_reason = "종료된 TCP 연결";
    }
}

/*
 * (개발지식을 위한 설명) 순서 맞추기 알고리즘:
 *   1) seq 를 펼친다(32비트 감김 처리).
 *   2) 이미 받은 범위면 재전송 → 버림.
 *   3) pending[seq] 에 넣는다(같은 seq 의 내용이 서로 앞부분 관계가 아니면 어느 쪽이 진짜인지 모르므로 포기).
 *   4) pending 맨 앞 세그먼트가 next_seq 이하에서 시작하면 겹친 앞부분을 잘라 buffer 에 붙이고 drain.
 *      이를 더 이을 수 없을 때까지 반복한다. 중간에 빈 구간(패킷 손실)이 있으면 그 뒤는 pending 에서 기다린다.
 *   5) 기다리는 세그먼트가 1024개를 넘으면 손실로 보고 포기(메모리 상한).
 */
void MonitorDecoder::push(const StreamKey& key, Stream& stream, const PacketPtr& packet, std::int64_t seq) {
    ByteView payload = packet->data();
    if (stream.bad_reason) {
        record(key, stream, packet, ByteVec(payload.begin(), payload.end()), seq, "unknown", "tcp_fragment",
               *stream.bad_reason);
        return;
    }
    // SYN 을 못 본 오프라인 흐름은 처음 받은 seq 를 시작점으로 삼는다.
    if (!stream.next_seq) {
        stream.next_seq = seq;
    }
    // 32비트 seq 를 next_seq 기준 ±2^31 범위로 펼쳐, seq 가 0 으로 감겨도 계속 증가하는 값으로 다룬다.
    const std::int64_t next = *stream.next_seq;
    // (개발지식을 위한 설명) (seq - next) 를 [-2^31, 2^31) 범위의 차이로 바꿔 next 에 더한다. 예: next=2^32-10, 받은 seq=5 → 차이 +15 → 펼친 seq=2^32+5.
    seq = next + (py_mod(seq - next + (kSeqModulus >> 1), kSeqModulus) - (kSeqModulus >> 1));
    // 이미 받은 범위 안의 재전송은 버린다.
    if (seq + static_cast<std::int64_t>(payload.size()) <= next) {
        return;
    }
    // 같은 시작 seq 의 두 세그먼트는 한쪽이 다른 쪽의 앞부분이어야 한다. 아니면 어느 바이트가 맞는지 알 수 없다.
    // 시작 seq 가 다른 겹침은 여기서 비교하지 않고 앞서 온 바이트를 쓴다.
    auto prior = stream.pending.find(seq);
    if (prior != stream.pending.end()) {
        ByteView before = prior->second->data();
        if (!(starts_with(before, payload) || starts_with(payload, before))) {
            stream.bad_reason = "TCP 재전송 바이트 충돌";
            flush(key, stream, *stream.bad_reason);
            record(key, stream, packet, ByteVec(payload.begin(), payload.end()), seq, "unknown", "tcp_fragment",
                   *stream.bad_reason);
            return;
        }
    }
    if (prior == stream.pending.end() || payload.size() > prior->second->data().size()) {
        stream.pending[seq] = packet;
    }
    while (!stream.pending.empty()) {
        auto first = stream.pending.begin();  // (언어/문법 설명) map 의 begin() 은 가장 작은 키. first->first 는 키(seq), first->second 는 값(패킷).
        std::int64_t start = first->first;
        if (start > *stream.next_seq) {
            break;
        }
        PacketPtr segment = first->second;
        stream.pending.erase(first);
        // next_seq 앞에서 시작한 세그먼트는 이미 받은 앞부분을 잘라 낸다.
        ByteView rest = sub(segment->data(), static_cast<std::size_t>(*stream.next_seq - start));
        if (!rest.empty()) {
            stream.origins.push_back(Origin{segment, *stream.next_seq, rest.size()});
            stream.buffer.insert(stream.buffer.end(), rest.begin(), rest.end());
            *stream.next_seq += static_cast<std::int64_t>(rest.size());
            drain(key, stream);
            if (stream.bad_reason) {
                return;
            }
        }
    }
    if (stream.pending.size() > kMaxPending) {
        stream.bad_reason = "TCP 누락으로 재조립 대기 한도 초과";
        flush(key, stream, *stream.bad_reason);
    }
}

// (언어/문법 설명) streams_.at(key) 는 키가 없으면 std::out_of_range 예외(있다고 확신하는 곳에서 버그를 드러내기 위해 [] 대신 at 사용).
void MonitorDecoder::finish() {
    for (const StreamKey& key : stream_order_) {
        flush(key, *streams_.at(key), "TCP 누락 또는 끝까지 수신되지 않은 메시지");
    }
}

}  // namespace pi::interpret::packet
