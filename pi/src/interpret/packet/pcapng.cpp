/*
 * [파일 개요] pcapng.cpp — PCAPNG 파서 구현
 *
 * (앱으로서 설명) 오프라인 도구·테스트용. 결과 Packet 은 실시간 캡처 adapter 가 만드는 것과 같은 모양이라
 *   MonitorDecoder 입장에서는 출처를 구분하지 않는다.
 *
 * (개발지식을 위한 설명) 파싱 흐름(read_pcapng):
 *   1) off 를 블록 단위로 전진. SHB 면 엔디언을 다시 정하고 인터페이스 목록을 비운다.
 *   2) 블록 길이 검증: 앞 길이 == 뒤 길이 이어야 정상(손상 파일 감지).
 *   3) IDB 면 linktype 과 if_tsresol(타임스탬프 단위) 기억, EPB 면 프레임 해석.
 *   4) Ethernet(14바이트 헤더: 목적지MAC 6, 출발MAC 6, EtherType 2) → VLAN 태그 건너뛰기 → IPv4(0x0800)
 *      → IP 헤더 길이 IHL×4 만큼 건너뛰어 TCP(프로토콜 6) 또는 UDP(17) 헤더 해석.
 *   네트워크 헤더(IP·TCP)는 빅 엔디언(네트워크 바이트 순서)이고, 파일 구조 정수는 SHB 가 정한 엔디언이다.
 *   그래서 이 파일에는 le_at(리틀)과 be(빅) 두 가지 읽기가 섞여 있다.
 */
#include "pcapng.hpp"

#include <cmath>
#include <filesystem>  // (언어/문법 설명) C++17 std::filesystem: 경로 다루기(stem() 으로 확장자 뺀 파일 이름 등).
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace pi::interpret::packet {

namespace {

// read_u32 는 엔디언에 맞춰 32비트 정수를 읽습니다(범위를 넘으면 DecodeError).
// PCAPNG 는 섹션마다 엔디언이 다를 수 있어 SHB 의 magic 으로 정한 값을 넘겨받는다.
// (개발지식을 위한 설명) 빅 엔디언 읽기: 첫 바이트가 최상위. 각 바이트를 24/16/8/0 비트만큼 밀어 OR 로 합친다.
std::uint32_t read_u32(ByteView raw, std::size_t offset, bool big) {
    if (offset + 4 > raw.size()) {
        throw DecodeError("PCAPNG field beyond end of file");
    }
    if (big) {
        // (언어/문법 설명) uint8_t 는 연산 때 int 로 승격된다. 0x80 이상 바이트를 << 24 하면 int 부호 비트를 넘으므로 첫 항을 uint32_t 로 먼저 바꾼다.
        return static_cast<std::uint32_t>(raw[offset]) << 24 | raw[offset + 1] << 16 | raw[offset + 2] << 8 |
               raw[offset + 3];
    }
    return static_cast<std::uint32_t>(le_at(raw, offset, 4));
}

// read_u16 은 엔디언에 맞춰 16비트 정수를 읽습니다(범위를 넘으면 DecodeError).
// IDB 의 linktype 과 옵션 머리를 읽는 데 씁니다.
std::uint16_t read_u16(ByteView raw, std::size_t offset, bool big) {
    if (offset + 2 > raw.size()) {
        throw DecodeError("PCAPNG field beyond end of file");
    }
    // (언어/문법 설명) 조건 ? 참값 : 거짓값 — 삼항 연산자.
    return big ? static_cast<std::uint16_t>(raw[offset] << 8 | raw[offset + 1])
               : static_cast<std::uint16_t>(le_at(raw, offset, 2));
}

// be 는 네트워크 바이트 순서(빅 엔디언) 정수입니다(범위 밖 바이트는 없는 것으로 본다, Python int.from_bytes(짧은 슬라이스)).
// IP·TCP 헤더 필드를 읽는 데 씁니다.
std::uint32_t be(ByteView v) {
    std::uint32_t value = 0;
    for (std::uint8_t b : v) {  // (언어/문법 설명) 범위 기반 for: span 의 모든 원소를 앞에서부터 순회한다.
        value = value << 8 | b;
    }
    return value;
}

// dotted 는 IPv4 주소 4바이트를 점 표기 문자열로 바꿉니다.
// Packet.src/dst 가 tshark·Python 과 같은 표기여야 서버 주소 필터가 맞는다.
// (개발지식을 위한 설명) IPv4 주소는 4바이트이고 사람이 읽는 표기는 "192.168.0.1" 처럼 각 바이트를 10진수로 점으로 잇는다.
std::string dotted(ByteView v) {
    return std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(v[2]) + "." + std::to_string(v[3]);
}

// TimeDivisor 는 타임스탬프 한 칸이 1초의 몇 분의 1인지입니다(10^n 또는 2^n).
// Python 은 큰 정수 나눗셈을 정확히 반올림하므로, 긴 실수로 나눠 차이를 줄인다(나노초 해상도에서 마지막 비트가 다를 수 있다).
// (언어/문법 설명) long double 은 플랫폼에 따라 80비트/128비트 확장 정밀도 실수. 64비트 타임스탬프를 나눌 때 double 보다 오차가 적다.
using TimeDivisor = long double;

}  // namespace

/*
 * (개발지식을 위한 설명) 상태 변수:
 *   ts_divs·linktypes — 인터페이스 번호(IDB 순서)별 시간 단위와 링크 타입. EPB 의 iface 로 찾는다.
 *   frame_num — Wireshark 의 프레임 번호처럼 EPB 마다 1씩 증가.
 *   big — 현재 섹션의 엔디언. off — 지금 읽는 블록의 시작 위치.
 */
std::vector<Packet> read_pcapng(ByteView raw, const std::string& capture) {
    std::vector<Packet> frames;
    std::vector<TimeDivisor> ts_divs;
    std::vector<std::uint16_t> linktypes;
    std::int64_t frame_num = 0;
    bool big = false;
    std::size_t off = 0;
    while (off + 12 <= raw.size()) {  // (개발지식을 위한 설명) 블록 최소 크기는 12바이트(타입 4 + 길이 4 + 끝 길이 4).
        std::uint32_t btype = read_u32(raw, off, big);
        std::uint32_t blen = read_u32(raw, off + 4, big);
        // Section Header Block: 엔디언이 바뀔 수 있으므로 magic 으로 다시 정하고 길이를 다시 읽는다. 섹션마다 인터페이스 목록이 새로 시작된다.
        if (btype == 0x0A0D0D0A) {
            ByteView bom = sub(raw, off + 8, off + 12);
            if (equals(bom, {0x4D, 0x3C, 0x2B, 0x1A})) {
                big = false;
            } else if (equals(bom, {0x1A, 0x2B, 0x3C, 0x4D})) {
                big = true;
            } else {
                throw DecodeError("Invalid PCAPNG byte-order magic");
            }
            btype = read_u32(raw, off, big);
            blen = read_u32(raw, off + 4, big);
            ts_divs.clear();
            linktypes.clear();
        }
        if (blen < 12 || off + blen > raw.size()) {
            throw DecodeError("Corrupt PCAPNG block offset=" + std::to_string(off) + " length=" + std::to_string(blen));
        }
        // 블록 끝 4바이트에 같은 길이가 반복되어야 정상 블록이다.
        if (read_u32(raw, off + blen - 4, big) != blen) {
            throw DecodeError("PCAPNG block trailer invalid at " + std::to_string(off));
        }
        if (btype == 1) {  // Interface Description Block(IDB)
            std::uint16_t linktype = read_u16(raw, off + 8, big);
            TimeDivisor ts_res = 1000000;
            std::size_t k = off + 16;
            while (k + 4 <= off + blen - 4) {
                std::uint16_t code = read_u16(raw, k, big);
                std::uint16_t length = read_u16(raw, k + 2, big);
                k += 4;
                if (code == 0) {
                    break;
                }
                // 옵션 9(if_tsresol): 최상위 비트가 0 이면 10^-n 초, 1 이면 2^-n 초 단위. 기본은 마이크로초.
                if (code == 9 && length) {
                    if (k >= raw.size()) {
                        throw DecodeError("PCAPNG option beyond end of file");
                    }
                    int n = raw[k];
                    ts_res = n < 128 ? std::pow(10.0L, n) : std::pow(2.0L, n - 128);
                }
                k += ((length + 3) / 4) * 4;
            }
            linktypes.push_back(linktype);
            ts_divs.push_back(ts_res);
        } else if (btype == 6) {  // Enhanced Packet Block(EPB)
            frame_num += 1;
            // EPB: 인터페이스 id, 64비트 타임스탬프(상·하위), 캡처 길이, 원래 길이 다음 offset 28 부터 프레임 데이터.
            std::uint32_t iface = read_u32(raw, off + 8, big);
            std::uint32_t ts_hi = read_u32(raw, off + 12, big);
            std::uint32_t ts_lo = read_u32(raw, off + 16, big);
            std::uint32_t caplen = read_u32(raw, off + 20, big);
            read_u32(raw, off + 24, big);
            if (iface >= linktypes.size()) {
                throw DecodeError("Missing interface description");
            }
            std::uint64_t ticks = static_cast<std::uint64_t>(ts_hi) << 32 | ts_lo;  // (개발지식을 위한 설명) 64비트 타임스탬프를 상위·하위 32비트로 나눠 저장하므로 다시 합친다. 단위는 IDB 의 if_tsresol(기본 마이크로초).
            double ts = static_cast<double>(static_cast<long double>(ticks) / ts_divs[iface]);
            ByteView data = sub(raw, off + 28, off + 28 + caplen);
            // 받은 캡처 파일은 Ethernet(linktype 1)이라 그것만 해석한다.
            if (linktypes[iface] == 1 && data.size() >= 14) {
                std::uint32_t ether = be(sub(data, 12, 14));
                std::size_t i = 14;
                // 802.1Q·802.1ad·QinQ 태그를 건너뛰어 실제 EtherType 을 찾는다.
                while ((ether == 0x8100 || ether == 0x88A8 || ether == 0x9100) && i + 4 <= data.size()) {
                    ether = be(sub(data, i + 2, i + 4));
                    i += 4;
                }
                if (ether == 0x0800 && data.size() >= i + 20) {
                    std::size_t header_len = (data[i] & 0x0F) * 4;  // (개발지식을 위한 설명) IPv4 첫 바이트 하위 4비트 = IHL(헤더 길이, 4바이트 단위). 옵션이 없으면 5 → 20바이트.
                    std::size_t total_len = be(sub(data, i + 2, i + 4));
                    std::uint32_t frag = be(sub(data, i + 6, i + 8));  // (개발지식을 위한 설명) flags(3비트)+fragment offset(13비트). 아래 frag & 0x1FFF 가 0 이 아니면 두 번째 이후 조각이다.
                    std::uint8_t protocol = data[i + 9];  // (개발지식을 위한 설명) IP 프로토콜 번호: 6=TCP, 17=UDP.
                    // 첫 조각이 아닌 IP 조각은 TCP/UDP 헤더가 없으므로 버린다.
                    if (header_len >= 20 && !(frag & 0x1FFF)) {
                        std::string src = dotted(sub(data, i + 12, i + 16));
                        std::string dst = dotted(sub(data, i + 16, i + 20));
                        ByteView ipdata = sub(data, i + header_len, i + total_len);
                        Packet packet;
                        packet.capture = capture;
                        packet.frame = frame_num;
                        packet.time_s = ts;
                        packet.src = src;
                        packet.dst = dst;
                        if (protocol == 6 && ipdata.size() >= 20) {
                            std::size_t tcp_hlen = (ipdata[12] >> 4) * 4;  // (개발지식을 위한 설명) TCP 12번째 바이트 상위 4비트 = data offset(헤더 길이, 4바이트 단위). 그 뒤부터가 payload.
                            if (tcp_hlen >= 20 && tcp_hlen <= ipdata.size()) {
                                packet.sport = static_cast<std::uint16_t>(be(sub(ipdata, 0, 2)));
                                packet.dport = static_cast<std::uint16_t>(be(sub(ipdata, 2, 4)));
                                packet.seq = be(sub(ipdata, 4, 8));
                                packet.ack = be(sub(ipdata, 8, 12));
                                packet.flags = ipdata[13];  // (개발지식을 위한 설명) TCP flags 바이트: FIN=0x01, SYN=0x02, RST=0x04, PSH=0x08, ACK=0x10. MonitorDecoder 가 SYN·RST 를 본다.
                                packet.proto = "TCP";
                                ByteView payload = sub(ipdata, tcp_hlen);
                                packet.payload = msg::make_bytes(ByteVec(payload.begin(), payload.end()));  // (언어/문법 설명) span 은 원본 파일 버퍼를 가리키므로 여기서 vector 로 복사해 공유 포인터(msg::Bytes)로 만든다. 파일 버퍼가 사라져도 Packet 이 살아남게 하려는 것.
                                frames.push_back(std::move(packet));  // (언어/문법 설명) std::move 는 "이 객체를 더 쓰지 않으니 내용을 옮겨 가라"는 표시. 문자열·포인터를 복사하지 않고 이동한다.
                            }
                        } else if (protocol == 17 && ipdata.size() >= 8) {
                            packet.sport = static_cast<std::uint16_t>(be(sub(ipdata, 0, 2)));
                            packet.dport = static_cast<std::uint16_t>(be(sub(ipdata, 2, 4)));
                            std::size_t ulen = be(sub(ipdata, 4, 6));
                            packet.proto = "UDP";
                            ByteView payload = sub(ipdata, 8, ulen);
                            packet.payload = msg::make_bytes(ByteVec(payload.begin(), payload.end()));
                            frames.push_back(std::move(packet));
                        }
                    }
                }
            }
        }
        off += blen;
    }
    if (off != raw.size()) {
        throw DecodeError("Partial PCAPNG final block");
    }
    return frames;
}

std::vector<Packet> read_pcapng_file(const std::string& path) {
    std::ifstream file(path, std::ios::binary);  // (언어/문법 설명) ifstream 은 파일 입력 스트림. binary 모드는 줄바꿈 변환 없이 바이트를 그대로 읽는다. 객체가 소멸할 때 파일이 자동으로 닫힌다(RAII).
    if (!file) {
        throw std::runtime_error("파일을 열 수 없습니다: " + path);
    }
    std::stringstream text;
    text << file.rdbuf();  // (언어/문법 설명) rdbuf() 를 스트림에 흘려 넣으면 파일 전체를 한 번에 읽는 관용구가 된다.
    const std::string bytes = text.str();
    ByteView view(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());  // (언어/문법 설명) std::string 의 char 메모리를 uint8_t 바이트로 다시 본다. bytes 가 이 함수 끝까지 살아 있으므로 view 가 안전하다.
    return read_pcapng(view, std::filesystem::path(path).stem().string());
}

}  // namespace pi::interpret::packet
