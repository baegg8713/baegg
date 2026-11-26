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
std::vector<Packet> read_pcapng(ByteView raw, const std::string& capture);

// read_pcapng_file 은 파일을 읽어 read_pcapng 를 부릅니다(capture 는 파일 이름에서 확장자를 뺀 것).
// 파일을 열 수 없으면 std::runtime_error.
std::vector<Packet> read_pcapng_file(const std::string& path);

}  // namespace pi::interpret::packet
