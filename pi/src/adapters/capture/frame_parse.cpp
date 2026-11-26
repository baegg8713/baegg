#include "adapters/capture/frame_parse.hpp"

#include <algorithm>

#include <pcap/dlt.h>

namespace pi::adapters::capture_detail {

namespace {

// be16 는 big-endian 16비트 값을 읽습니다.
// 네트워크 헤더는 모두 network byte order 라 호스트 엔디언과 무관하게 바이트로 조립한다.
std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }

// be32 는 big-endian 32비트 값을 읽습니다.
// TCP seq·ack 를 원래 값(상대값 아님)으로 넘기기 위해 쓴다.
std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

// kEtherIpv4 는 IPv4 EtherType 값입니다.
// 이 앱은 IPv4 게임 서버만 다루므로 IPv6(0x86DD)는 버린다.
constexpr std::uint16_t kEtherIpv4 = 0x0800;

// dotted 는 IPv4 주소 4바이트를 "a.b.c.d" 로 바꿉니다.
// Python 의 '.'.join(str(v)) 와 같은 표기라야 해석 계층의 서버 비교·peer 문자열이 맞는다.
std::string dotted(const std::uint8_t* p) {
    return std::to_string(p[0]) + '.' + std::to_string(p[1]) + '.' + std::to_string(p[2]) + '.' + std::to_string(p[3]);
}

}  // namespace

std::optional<TcpSegment> parse_tcp_frame(int linktype, const std::uint8_t* data, std::size_t length) {
    std::size_t i = 0;
    std::uint16_t ether = 0;
    bool tagged = false;
    switch (linktype) {
        case DLT_EN10MB:
            if (length < 14) return std::nullopt;
            ether = be16(data + 12);
            i = 14;
            tagged = true;
            break;
        case DLT_LINUX_SLL:
            // 16바이트 cooked 헤더, 프로토콜은 끝 2바이트.
            if (length < 16) return std::nullopt;
            ether = be16(data + 14);
            i = 16;
            tagged = true;
            break;
        case DLT_LINUX_SLL2:
            // 20바이트 cooked v2 헤더, 프로토콜은 맨 앞 2바이트.
            if (length < 20) return std::nullopt;
            ether = be16(data);
            i = 20;
            tagged = true;
            break;
        case 12:
        case 14:
        case 101:  // LINKTYPE_RAW (파일에 저장된 값 그대로 오는 경우)
        case DLT_IPV4:
            if (length < 1 || (data[0] >> 4) != 4) return std::nullopt;
            ether = kEtherIpv4;
            break;
        default:
            return std::nullopt;
    }
    if (tagged) {
        while ((ether == 0x8100 || ether == 0x88A8 || ether == 0x9100) && i + 4 <= length) {
            ether = be16(data + i + 2);
            i += 4;
        }
    }
    if (ether != kEtherIpv4 || length < i + 20) return std::nullopt;
    const std::uint8_t* ip = data + i;
    std::size_t header_len = static_cast<std::size_t>(ip[0] & 0x0F) * 4;
    std::size_t total_len = be16(ip + 2);
    std::uint16_t frag = be16(ip + 6);
    std::uint8_t protocol = ip[9];
    if (header_len < 20 || (frag & 0x1FFF) || protocol != 6) return std::nullopt;
    // Python 슬라이스 data[i+header_len:i+total_len] 와 같게 캡처 길이로 자르고, 끝이 시작보다 앞이면 빈 값이다.
    std::size_t start = i + header_len;
    std::size_t end = total_len == 0 ? length : std::min(length, i + total_len);
    if (end <= start || end - start < 20) return std::nullopt;
    const std::uint8_t* tcp = data + start;
    std::size_t tcp_len = end - start;
    std::size_t tcp_hlen = static_cast<std::size_t>(tcp[12] >> 4) * 4;
    if (tcp_hlen < 20 || tcp_hlen > tcp_len) return std::nullopt;
    TcpSegment segment;
    segment.src = dotted(ip + 12);
    segment.dst = dotted(ip + 16);
    segment.sport = be16(tcp);
    segment.dport = be16(tcp + 2);
    segment.seq = be32(tcp + 4);
    segment.ack = be32(tcp + 8);
    segment.flags = tcp[13];
    segment.payload.assign(tcp + tcp_hlen, tcp + tcp_len);
    return segment;
}

}  // namespace pi::adapters::capture_detail
