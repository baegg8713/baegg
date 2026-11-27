/*
 * [파일 개요] adapters/capture/frame_parse.cpp
 *
 * (앱으로서 설명)
 *   parse_tcp_frame 의 구현. 캡처된 프레임의 바이트를 앞에서부터 차례로 읽으며
 *   링크 헤더 → (VLAN 태그) → IPv4 헤더 → TCP 헤더 순서로 벗겨 내고 남은 payload(게임 데이터)를 꺼낸다.
 *
 * (개발지식을 위한 설명)
 *   프로토콜 헤더 파싱의 기본 패턴: "현재 위치 i" 를 두고, 필요한 길이가 남았는지 먼저 확인한 뒤(경계 검사) 읽는다.
 *   길이 검사 없이 읽으면 잘린 패킷이나 악의적 패킷에서 버퍼 밖을 읽는 보안 버그(out-of-bounds read)가 된다.
 *   네트워크의 다바이트 정수는 big-endian(network byte order)이라 바이트를 시프트로 직접 조립한다.
 *
 * (언어/문법 설명)
 *   포인터 산술(data + 12 는 data 에서 12바이트 뒤의 주소)과 비트 연산(<<, |, &, >>)을 많이 쓴다.
 */
#include "adapters/capture/frame_parse.hpp"

#include <algorithm>  // (언어/문법 설명) std::min 등 표준 알고리즘

#include <pcap/dlt.h>  // (개발지식을 위한 설명) libpcap 의 링크 타입 상수(DLT_EN10MB 등) 정의만 가져온다.

namespace pi::adapters::capture_detail {

// (언어/문법 설명) 이름 없는 네임스페이스: 안의 함수는 이 .cpp 파일 안에서만 보인다(내부 링크). C 의 static 함수와 같은 효과.
namespace {

// be16 는 big-endian 16비트 값을 읽습니다.
// 네트워크 헤더는 모두 network byte order 라 호스트 엔디언과 무관하게 바이트로 조립한다.
// (언어/문법 설명) p[0] << 8 은 첫 바이트를 상위 8비트로 올리고 | p[1] 로 하위 바이트를 합친다.
//   uint8_t 는 연산 시 int 로 승격되므로 결과를 static_cast<std::uint16_t> 로 명시 변환한다.
std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }

// be32 는 big-endian 32비트 값을 읽습니다.
// TCP seq·ack 를 원래 값(상대값 아님)으로 넘기기 위해 쓴다.
// (언어/문법 설명) std::uint32_t{p[0]} 는 중괄호 초기화로 먼저 32비트로 넓힌 뒤 시프트한다.
//   int 로 승격된 값을 24비트 시프트하면 부호 비트를 건드려 미정의 동작이 될 수 있어 이를 피한다.
std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

// kEtherIpv4 는 IPv4 EtherType 값입니다.
// 이 앱은 IPv4 게임 서버만 다루므로 IPv6(0x86DD)는 버린다.
// (언어/문법 설명) constexpr: 컴파일 시점에 값이 정해지는 상수. 매크로(#define)보다 타입이 있어 안전하다.
constexpr std::uint16_t kEtherIpv4 = 0x0800;

// dotted 는 IPv4 주소 4바이트를 "a.b.c.d" 로 바꿉니다.
// Python 의 '.'.join(str(v)) 와 같은 표기라야 해석 계층의 서버 비교·peer 문자열이 맞는다.
std::string dotted(const std::uint8_t* p) {
    return std::to_string(p[0]) + '.' + std::to_string(p[1]) + '.' + std::to_string(p[2]) + '.' + std::to_string(p[3]);
}

}  // namespace

/*
 * (앱으로서 설명) 캡처 스레드에서 패킷마다 불린다. 결과가 비면 그 패킷은 해석 계층으로 가지 않는다.
 * (개발지식을 위한 설명) 단계별 처리:
 *   1) linktype 으로 링크 헤더 길이와 EtherType(다음 층이 무엇인지) 위치를 정한다.
 *   2) VLAN 태그(0x8100 802.1Q, 0x88A8 802.1ad, 0x9100 QinQ)는 4바이트씩 건너뛴다.
 *   3) IPv4 헤더: 첫 바이트 하위 4비트(IHL)×4 = 헤더 길이, [2..3] total length, [6..7] flags+fragment offset, [9] 프로토콜(6=TCP).
 *   4) TCP 헤더: [12] 상위 4비트(data offset)×4 = 헤더 길이, [13] flags. 그 뒤가 payload.
 * (언어/문법 설명) switch-case 에서 break 를 빠뜨리면 다음 case 로 넘어간다(fall-through). 여기서는
 *   case 12: case 14: case 101: case DLT_IPV4: 처럼 여러 값을 같은 처리로 묶을 때 그 성질을 일부러 쓴다.
 */
std::optional<TcpSegment> parse_tcp_frame(int linktype, const std::uint8_t* data, std::size_t length) {
    std::size_t i = 0;  // (개발지식을 위한 설명) 현재 읽는 위치(바이트 오프셋). 층을 벗길 때마다 앞으로 간다.
    std::uint16_t ether = 0;
    bool tagged = false;  // (앱으로서 설명) VLAN 태그가 붙을 수 있는 링크 형식인지
    switch (linktype) {
        case DLT_EN10MB:
            // (개발지식을 위한 설명) Ethernet: 목적지 MAC 6 + 출발지 MAC 6 + EtherType 2 = 14바이트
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
        // (개발지식을 위한 설명) RAW: 링크 헤더 없이 IP 헤더부터 시작한다(tun 장치 등). 12·14·101 은 OS·파일마다 다른 RAW 번호다.
        case 12:
        case 14:
        case 101:  // LINKTYPE_RAW (파일에 저장된 값 그대로 오는 경우)
        case DLT_IPV4:
            // (개발지식을 위한 설명) IP 헤더 첫 바이트의 상위 4비트가 버전이다. 4 가 아니면 IPv4 가 아니다.
            if (length < 1 || (data[0] >> 4) != 4) return std::nullopt;
            ether = kEtherIpv4;
            break;
        default:
            return std::nullopt;  // (앱으로서 설명) 모르는 링크 형식은 해석하지 않는다.
    }
    if (tagged) {
        // (개발지식을 위한 설명) VLAN 태그는 [TPID 2][TCI 2] 4바이트이고, 그 뒤 2바이트가 진짜 EtherType 이다.
        //   여러 겹(QinQ)일 수 있어 while 로 반복해서 벗긴다.
        while ((ether == 0x8100 || ether == 0x88A8 || ether == 0x9100) && i + 4 <= length) {
            ether = be16(data + i + 2);
            i += 4;
        }
    }
    if (ether != kEtherIpv4 || length < i + 20) return std::nullopt;  // (개발지식을 위한 설명) IPv4 최소 헤더는 20바이트
    const std::uint8_t* ip = data + i;  // (언어/문법 설명) 포인터 산술: IP 헤더 시작 주소
    std::size_t header_len = static_cast<std::size_t>(ip[0] & 0x0F) * 4;  // (개발지식을 위한 설명) IHL 은 4바이트 단위
    std::size_t total_len = be16(ip + 2);
    std::uint16_t frag = be16(ip + 6);
    std::uint8_t protocol = ip[9];
    // (개발지식을 위한 설명) frag & 0x1FFF 는 fragment offset. 0 이 아니면 둘째 이후 조각이라 TCP 헤더가 없다. protocol 6 = TCP.
    if (header_len < 20 || (frag & 0x1FFF) || protocol != 6) return std::nullopt;
    // Python 슬라이스 data[i+header_len:i+total_len] 와 같게 캡처 길이로 자르고, 끝이 시작보다 앞이면 빈 값이다.
    std::size_t start = i + header_len;
    // (언어/문법 설명) 조건 연산자 a ? b : c. total_len 이 0(TSO)이면 캡처된 끝까지, 아니면 둘 중 짧은 쪽.
    std::size_t end = total_len == 0 ? length : std::min(length, i + total_len);
    if (end <= start || end - start < 20) return std::nullopt;  // (개발지식을 위한 설명) TCP 최소 헤더도 20바이트
    const std::uint8_t* tcp = data + start;
    std::size_t tcp_len = end - start;
    std::size_t tcp_hlen = static_cast<std::size_t>(tcp[12] >> 4) * 4;  // (개발지식을 위한 설명) data offset(상위 4비트)×4. 옵션 포함 헤더 길이
    if (tcp_hlen < 20 || tcp_hlen > tcp_len) return std::nullopt;
    TcpSegment segment;
    segment.src = dotted(ip + 12);   // (개발지식을 위한 설명) IPv4 헤더 [12..15] 출발지 주소
    segment.dst = dotted(ip + 16);   // (개발지식을 위한 설명) IPv4 헤더 [16..19] 목적지 주소
    segment.sport = be16(tcp);       // (개발지식을 위한 설명) TCP [0..1] 출발 포트, [2..3] 목적 포트, [4..7] seq, [8..11] ack
    segment.dport = be16(tcp + 2);
    segment.seq = be32(tcp + 4);
    segment.ack = be32(tcp + 8);
    segment.flags = tcp[13];
    segment.payload.assign(tcp + tcp_hlen, tcp + tcp_len);  // (언어/문법 설명) assign(시작 포인터, 끝 포인터): 반열린 구간 [시작, 끝)을 복사
    return segment;  // (언어/문법 설명) TcpSegment 를 반환하면 optional<TcpSegment> 로 자동 변환된다(값 있음).
}

}  // namespace pi::adapters::capture_detail
