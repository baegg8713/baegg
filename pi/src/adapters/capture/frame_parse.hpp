// 캡처한 링크 계층 프레임에서 IPv4/TCP 세그먼트를 꺼내는 순수 함수입니다.
// libpcap 없이 바이트만으로 테스트하려고 캡처 스레드에서 떼어 둡니다. 규칙은 legacy read_pcapng(Ethernet 부분)과 같다.
/*
 * [파일 개요] adapters/capture/frame_parse.hpp
 *
 * (앱으로서 설명)
 *   Pi 는 노트북과 게임 서버 사이에서 라우터 역할을 하므로, 노트북의 거상 트래픽이 Pi 의 네트워크 카드를 지나간다.
 *   libpcap 이 잡아 주는 것은 "링크 계층 프레임"(Ethernet 헤더 + IP 헤더 + TCP 헤더 + 데이터)이다.
 *   이 헤더는 그 프레임에서 앱이 실제로 필요한 TCP 정보(주소·포트·seq·flags·payload)만 꺼내는 함수를 선언한다.
 *   결과(TcpSegment)는 capture_adapter.cpp 에서 msg::CapturedPacket 으로 바뀌어 버스로 해석 계층(interpret/packet)에 간다.
 *
 * (개발지식을 위한 설명)
 *   네트워크 패킷은 양파처럼 층이 쌓여 있다(OSI/TCP-IP 모델):
 *     [링크 계층 헤더(Ethernet 14B 등)] [IPv4 헤더(20B~)] [TCP 헤더(20B~)] [payload = 게임 데이터]
 *   "순수 함수"(입력 바이트 → 출력 값, 부수 효과 없음)로 떼어 두면 실제 네트워크 없이 바이트 배열만으로 단위 테스트할 수 있다.
 *   이것이 I/O(캡처)와 로직(파싱)을 분리하는 흔한 설계 기법이다.
 *
 * (언어/문법 설명)
 *   헤더(.hpp)에는 선언만, 구현은 .cpp 에 둔다. 다른 파일은 #include 로 선언만 보고 링크 단계에서 구현과 연결된다.
 */
#pragma once  // (언어/문법 설명) 같은 헤더가 한 번역 단위에 여러 번 include 되어도 한 번만 읽게 하는 컴파일러 지시문(include guard 대용).

#include <cstddef>   // (언어/문법 설명) std::size_t(메모리 크기·인덱스용 부호 없는 정수)
#include <cstdint>   // (언어/문법 설명) std::uint8_t·uint16_t·uint32_t 같은 크기가 정해진 정수 타입
#include <optional>  // (언어/문법 설명) std::optional: "값이 있거나 없음"을 표현하는 C++17 타입
#include <string>
#include <vector>

// (언어/문법 설명) 중첩 네임스페이스 선언(C++17 문법 a::b::c). "_detail" 은 내부 구현용이라는 관례적 이름이다.
namespace pi::adapters::capture_detail {

// TcpSegment 는 프레임 하나에서 꺼낸 TCP 세그먼트입니다(Python Packet 의 주소·seq·flags·payload).
// 해석 계층에 넘길 CapturedPacket 과 최근 패킷 저장(JSONL)이 같은 값을 쓰게 하려고 따로 둡니다.
/*
 * (앱으로서 설명) 게임 패킷 하나에서 해석 계층이 필요로 하는 값의 묶음. src/dst 는 "10.42.1.2" 같은 문자열 IP,
 *   sport/dport 로 게임 포트(8000·4011)인지와 방향(C2S/S2C)을 가른다.
 * (개발지식을 위한 설명) TCP 는 바이트 스트림이라 seq(순서 번호)로 조각을 다시 이어 붙인다(재조립은 MonitorDecoder 가 한다).
 *   flags 는 SYN(연결 시작)·FIN/RST(연결 종료)·ACK 등의 비트 묶음이다.
 * (언어/문법 설명) 멤버 선언에 "= 0" 을 붙이는 것은 기본 멤버 초기화(C++11). TcpSegment s; 만 해도 0 으로 시작한다.
 */
struct TcpSegment {
    std::string src;
    std::string dst;
    std::uint16_t sport = 0;  // (개발지식을 위한 설명) 포트 번호는 0~65535 라 16비트 부호 없는 정수로 충분하다.
    std::uint16_t dport = 0;
    std::uint32_t seq = 0;
    std::uint32_t ack = 0;
    std::uint8_t flags = 0;  // (개발지식을 위한 설명) TCP 헤더 13번째 바이트: FIN=0x01, SYN=0x02, RST=0x04, PSH=0x08, ACK=0x10
    std::vector<std::uint8_t> payload;  // (언어/문법 설명) 가변 길이 바이트 배열. TCP 헤더 뒤의 실제 게임 데이터.
};

// parse_tcp_frame 은 linktype(pcap_datalink 의 DLT 값) 프레임에서 IPv4 TCP 세그먼트를 꺼냅니다. 아니면 비어 있습니다.
// Pi 의 eth0 은 Ethernet 이지만 any·tun·cooked 캡처와 저장 파일도 읽을 수 있게 EN10MB·LINUX_SLL·LINUX_SLL2·RAW 를 다룬다.
// 802.1Q·802.1ad·QinQ 태그는 건너뛰고, 첫 조각이 아닌 IP 조각(fragment offset ≠ 0)은 TCP 헤더가 없어 버린다(read_pcapng 와 같다).
// IP total length 가 0 이면(TSO 로 길이를 비운 송신 프레임) 캡처된 끝까지를 IP 데이터로 본다(Python 은 버렸다).
/*
 * (앱으로서 설명) 캡처 스레드가 패킷을 받을 때마다 부른다. 게임과 무관한 패킷(IPv6, UDP 등)이면 빈 값을 돌려 버리게 한다.
 * (개발지식을 위한 설명) linktype 은 "이 프레임 맨 앞에 어떤 링크 헤더가 붙어 있는가"를 알려 주는 libpcap 값(DLT_*)이다.
 *   같은 IP 패킷도 Ethernet 인터페이스에서는 14바이트 헤더, "any" 인터페이스(cooked)에서는 16/20바이트 헤더가 붙는다.
 * (언어/문법 설명) 반환형 std::optional<TcpSegment>: 성공하면 값을, 실패하면 std::nullopt 를 돌려준다.
 *   예외나 bool+출력 인자 대신 "없을 수 있음"을 타입으로 드러내는 현대 C++ 관용구다.
 *   const std::uint8_t* data + length 는 "읽기 전용 바이트 버퍼와 그 길이"를 받는 C 스타일 인자 쌍이다.
 */
std::optional<TcpSegment> parse_tcp_frame(int linktype, const std::uint8_t* data, std::size_t length);

}  // namespace pi::adapters::capture_detail
