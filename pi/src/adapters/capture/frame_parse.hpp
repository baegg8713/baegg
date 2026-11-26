// 캡처한 링크 계층 프레임에서 IPv4/TCP 세그먼트를 꺼내는 순수 함수입니다.
// libpcap 없이 바이트만으로 테스트하려고 캡처 스레드에서 떼어 둡니다. 규칙은 legacy read_pcapng(Ethernet 부분)과 같다.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pi::adapters::capture_detail {

// TcpSegment 는 프레임 하나에서 꺼낸 TCP 세그먼트입니다(Python Packet 의 주소·seq·flags·payload).
// 해석 계층에 넘길 CapturedPacket 과 최근 패킷 저장(JSONL)이 같은 값을 쓰게 하려고 따로 둡니다.
struct TcpSegment {
    std::string src;
    std::string dst;
    std::uint16_t sport = 0;
    std::uint16_t dport = 0;
    std::uint32_t seq = 0;
    std::uint32_t ack = 0;
    std::uint8_t flags = 0;
    std::vector<std::uint8_t> payload;
};

// parse_tcp_frame 은 linktype(pcap_datalink 의 DLT 값) 프레임에서 IPv4 TCP 세그먼트를 꺼냅니다. 아니면 비어 있습니다.
// Pi 의 eth0 은 Ethernet 이지만 any·tun·cooked 캡처와 저장 파일도 읽을 수 있게 EN10MB·LINUX_SLL·LINUX_SLL2·RAW 를 다룬다.
// 802.1Q·802.1ad·QinQ 태그는 건너뛰고, 첫 조각이 아닌 IP 조각(fragment offset ≠ 0)은 TCP 헤더가 없어 버린다(read_pcapng 와 같다).
// IP total length 가 0 이면(TSO 로 길이를 비운 송신 프레임) 캡처된 끝까지를 IP 데이터로 본다(Python 은 버렸다).
std::optional<TcpSegment> parse_tcp_frame(int linktype, const std::uint8_t* data, std::size_t length);

}  // namespace pi::adapters::capture_detail
