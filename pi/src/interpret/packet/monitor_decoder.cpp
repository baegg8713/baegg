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
constexpr std::int64_t kSeqModulus = std::int64_t{1} << 32;

// is_server_port 는 포트가 게임 서버 포트인지 봅니다.
// feed 가 출발·도착 포트로 방향을 정하는 데 씁니다.
bool is_server_port(std::uint16_t port) { return port == kGamePort || port == kAuxPort; }

// py_mod 는 Python 의 a % m(결과가 항상 0 이상)입니다.
// C++ % 는 음수에서 음수를 돌려주므로 seq 펼치기·감기에 그대로 쓰면 결과가 달라진다.
std::int64_t py_mod(std::int64_t a, std::int64_t m) {
    std::int64_t r = a % m;
    return r < 0 ? r + m : r;
}

// round_half_even 은 CPython _PyTime_RoundHalfEven 입니다.
// datetime.fromtimestamp 가 마이크로초를 이 방식으로 반올림하므로 같은 시각 문자열을 내려고 둡니다.
double round_half_even(double x) {
    double rounded = std::round(x);
    if (std::fabs(x - rounded) == 0.5) {
        rounded = 2.0 * std::round(x / 2.0);
    }
    return rounded;
}

}  // namespace

std::uint32_t Record::tcp_seq() const { return static_cast<std::uint32_t>(py_mod(seq, kSeqModulus)); }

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
    std::tm tm{};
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

void MonitorDecoder::drain(const StreamKey& key, Stream& stream) {
    const bool s2c_game = key.direction == msg::Direction::S2C && key.port == kGamePort;
    const std::size_t header = s2c_game ? 7 : 2;
    while (stream.buffer.size() >= header) {
        PacketPtr packet = stream.origins.front().packet;
        std::int64_t seq = stream.origins.front().start;
        std::size_t length = stream.buffer[0] | stream.buffer[1] << 8;
        if (length < header || (header == 7 && stream.buffer[2] != 0)) {
            stream.bad_reason = "메시지 헤더 불일치";
            flush(key, stream, *stream.bad_reason);
            return;
        }
        // 메시지가 아직 다 오지 않았다. 다음 세그먼트를 기다린다.
        if (length > stream.buffer.size()) {
            return;
        }
        ByteVec raw(stream.buffer.begin(), stream.buffer.begin() + static_cast<std::ptrdiff_t>(length));
        stream.buffer.erase(stream.buffer.begin(), stream.buffer.begin() + static_cast<std::ptrdiff_t>(length));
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
        try {
            DecodeOutput result = decode(raw, key.direction, key.port, stream.player_id, lookup_);
            // 기록하지 않기로 한 메시지(무시 opcode, keepalive).
            if (!result.result) {
                continue;
            }
            decoded = std::move(*result.result);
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
            status = final_kind == "unknown" ? "unknown" : decoded.value("complete", false) ? "decoded" : "partial";
        } catch (const DecodeError& error) {
            // 구조가 맞지 않은 메시지도 버리지 않고 원본 바이트와 오류를 기록한다. 다른 예외는 호출자로 올라간다.
            decoded = Json{{"kind", "decode_error"}, {"error", error.what()}};
            status = "unknown";
        }
        record(key, stream, packet, std::move(raw), seq, std::move(status), "message", std::nullopt, opcode,
               std::move(decoded));
    }
}

void MonitorDecoder::flush(const StreamKey& key, Stream& stream, const std::string& reason) {
    if (!stream.buffer.empty()) {
        const Origin& origin = stream.origins.front();
        record(key, stream, origin.packet, stream.buffer, origin.start, "unknown", "tcp_fragment", reason);
        stream.buffer.clear();
        stream.origins.clear();
    }
    for (const auto& [seq, packet] : stream.pending) {
        ByteView data = packet->data();
        record(key, stream, packet, ByteVec(data.begin(), data.end()), seq, "unknown", "tcp_fragment", reason);
    }
    stream.pending.clear();
}

void MonitorDecoder::feed(const Packet& packet) { feed(std::make_shared<const Packet>(packet)); }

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
    bool syn = packet->flags & 2;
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
        auto first = stream.pending.begin();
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

void MonitorDecoder::finish() {
    for (const StreamKey& key : stream_order_) {
        flush(key, *streams_.at(key), "TCP 누락 또는 끝까지 수신되지 않은 메시지");
    }
}

}  // namespace pi::interpret::packet
