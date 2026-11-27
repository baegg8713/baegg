/*
 * [파일 개요] pcapng.hpp — 저장된 캡처 파일(.pcapng)을 읽어 디코더 입력(Packet)으로 바꾸는 함수 선언
 *
 * (앱으로서 설명) 실제 앱은 libpcap 으로 실시간 캡처한다(adapters/capture). 이 파일은 실행 경로가 아니라
 *   "이미 저장한 캡처 파일"을 다시 해석하는 경로다: tools/decode_pcap.cpp(오프라인 해석 도구)와 테스트
 *   (tests/interpret/packet)가 이것으로 파일을 읽어 MonitorDecoder::feed 에 넣는다. 그래서 실시간과 오프라인이 같은 해석 코드를 탄다.
 *
 * (개발지식을 위한 설명) PCAPNG(PCAP Next Generation)는 Wireshark 가 쓰는 블록 기반 캡처 파일 형식이다.
 *   파일은 [블록 타입 4B][블록 길이 4B][본문...][블록 길이 4B] 블록의 연속이다. 주요 블록:
 *   - SHB(Section Header Block, 0x0A0D0D0A): 섹션 시작. byte-order magic(0x1A2B3C4D)으로 이후 정수의 엔디언을 정한다.
 *   - IDB(Interface Description Block, 1): 캡처 인터페이스 하나. linktype(1=Ethernet)과 타임스탬프 해상도 옵션.
 *   - EPB(Enhanced Packet Block, 6): 패킷 하나. 어느 인터페이스인지, 타임스탬프, 캡처한 바이트.
 *   EPB 안의 바이트는 Ethernet 프레임 → IPv4 헤더 → TCP/UDP 헤더 → payload 순으로 겹겹이 싸여 있다(프로토콜 스택).
 */
// PCAPNG 캡처 파일을 Packet 목록으로 읽는 함수입니다(Python gersang_pcap_offline_decoder.read_pcapng).
// Wireshark 없이 노트북에서 저장한 캡처를 오프라인 도구(tools/decode_pcap)와 테스트가 해석하게 하려고 둡니다.
#pragma once

#include <string>
#include <vector>

#include "bytes.hpp"
#include "monitor_decoder.hpp"

namespace pi::interpret::packet {

// read_pcapng 는 PCAPNG 바이트열 전체를 읽어 Ethernet/IPv4 의 TCP·UDP 프레임을 Packet 목록으로 돌려줍니다.
// SHB 의 byte-order magic 으로 엔디언을 정하고, IDB 마다 linktype 과 시간 해상도(if_tsresol)를 기억한다.
// VLAN 태그는 건너뛰고, IP 조각(fragment offset ≠ 0)과 Ethernet 이 아닌 linktype 은 버린다. 블록이 깨졌으면 DecodeError.
// capture 는 Packet.capture 에 넣을 출처 이름(Python 은 파일 stem)이다.
// (언어/문법 설명) const std::string& 는 "복사하지 않고 읽기만 하는 참조" 로 문자열을 받는 관용 형태다. 반환은 vector 값이지만 이동(move)·RVO 로 복사 비용이 거의 없다.
std::vector<Packet> read_pcapng(ByteView raw, const std::string& capture);

// read_pcapng_file 은 파일을 읽어 read_pcapng 를 부릅니다(capture 는 파일 이름에서 확장자를 뺀 것).
// 파일을 열 수 없으면 std::runtime_error.
std::vector<Packet> read_pcapng_file(const std::string& path);

}  // namespace pi::interpret::packet
