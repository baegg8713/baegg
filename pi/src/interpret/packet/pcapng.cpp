#include "pcapng.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace pi::interpret::packet {

namespace {

// read_u32 는 엔디언에 맞춰 32비트 정수를 읽습니다(범위를 넘으면 DecodeError).
// PCAPNG 는 섹션마다 엔디언이 다를 수 있어 SHB 의 magic 으로 정한 값을 넘겨받는다.
std::uint32_t read_u32(ByteView raw, std::size_t offset, bool big) {
    if (offset + 4 > raw.size()) {
        throw DecodeError("PCAPNG field beyond end of file");
    }
    if (big) {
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
    return big ? static_cast<std::uint16_t>(raw[offset] << 8 | raw[offset + 1])
               : static_cast<std::uint16_t>(le_at(raw, offset, 2));
}

// be 는 네트워크 바이트 순서(빅 엔디언) 정수입니다(범위 밖 바이트는 없는 것으로 본다, Python int.from_bytes(짧은 슬라이스)).
// IP·TCP 헤더 필드를 읽는 데 씁니다.
std::uint32_t be(ByteView v) {
    std::uint32_t value = 0;
    for (std::uint8_t b : v) {
        value = value << 8 | b;
    }
    return value;
}

// dotted 는 IPv4 주소 4바이트를 점 표기 문자열로 바꿉니다.
// Packet.src/dst 가 tshark·Python 과 같은 표기여야 서버 주소 필터가 맞는다.
std::string dotted(ByteView v) {
    return std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(v[2]) + "." + std::to_string(v[3]);
}

// TimeDivisor 는 타임스탬프 한 칸이 1초의 몇 분의 1인지입니다(10^n 또는 2^n).
// Python 은 큰 정수 나눗셈을 정확히 반올림하므로, 긴 실수로 나눠 차이를 줄인다(나노초 해상도에서 마지막 비트가 다를 수 있다).
using TimeDivisor = long double;

}  // namespace

std::vector<Packet> read_pcapng(ByteView raw, const std::string& capture) {
    std::vector<Packet> frames;
    std::vector<TimeDivisor> ts_divs;
    std::vector<std::uint16_t> linktypes;
    std::int64_t frame_num = 0;
    bool big = false;
    std::size_t off = 0;
    while (off + 12 <= raw.size()) {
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
            std::uint64_t ticks = static_cast<std::uint64_t>(ts_hi) << 32 | ts_lo;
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
                    std::size_t header_len = (data[i] & 0x0F) * 4;
                    std::size_t total_len = be(sub(data, i + 2, i + 4));
                    std::uint32_t frag = be(sub(data, i + 6, i + 8));
                    std::uint8_t protocol = data[i + 9];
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
                            std::size_t tcp_hlen = (ipdata[12] >> 4) * 4;
                            if (tcp_hlen >= 20 && tcp_hlen <= ipdata.size()) {
                                packet.sport = static_cast<std::uint16_t>(be(sub(ipdata, 0, 2)));
                                packet.dport = static_cast<std::uint16_t>(be(sub(ipdata, 2, 4)));
                                packet.seq = be(sub(ipdata, 4, 8));
                                packet.ack = be(sub(ipdata, 8, 12));
                                packet.flags = ipdata[13];
                                packet.proto = "TCP";
                                ByteView payload = sub(ipdata, tcp_hlen);
                                packet.payload = msg::make_bytes(ByteVec(payload.begin(), payload.end()));
                                frames.push_back(std::move(packet));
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
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("파일을 열 수 없습니다: " + path);
    }
    std::stringstream text;
    text << file.rdbuf();
    const std::string bytes = text.str();
    ByteView view(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
    return read_pcapng(view, std::filesystem::path(path).stem().string());
}

}  // namespace pi::interpret::packet
