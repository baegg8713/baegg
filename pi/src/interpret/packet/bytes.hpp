// 패킷 해석에서 쓰는 바이트열 도구입니다(Python bytes 슬라이스·int.from_bytes·struct.unpack_from 대응).
// 원본 Python 이 슬라이스 범위를 넘어도 짧은 결과를 돌려주는 동작에 기대는 곳이 많아, 같은 의미를 한곳에 모아 옮깁니다.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace pi::interpret::packet {

// ByteView 는 복사 없이 읽는 바이트열 조각입니다.
// 메시지 본문을 여러 번 잘라 읽으므로 vector 복사 대신 span 을 넘깁니다.
using ByteView = std::span<const std::uint8_t>;

// ByteVec 은 소유하는 바이트열입니다.
// 재조립 버퍼·메시지 원본처럼 원래 패킷보다 오래 살아야 하는 값에 씁니다.
using ByteVec = std::vector<std::uint8_t>;

// DecodeError 는 Python 해석기의 ValueError(UnicodeDecodeError 포함)에 해당하는 해석 실패입니다.
// MonitorDecoder.drain 이 이 예외만 잡아 decode_error 레코드로 남기고, 다른 예외는 캡처를 멈추게 하려고 따로 둡니다.
class DecodeError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// sub 는 Python 의 v[start:end] 처럼 범위를 넘으면 잘라 낸 조각을 돌려줍니다.
// 원본 해석이 짧은 메시지에서도 슬라이스 비교로 조용히 불일치를 내므로, 예외 없이 같은 결과를 내야 합니다.
inline ByteView sub(ByteView v, std::size_t start, std::size_t end = static_cast<std::size_t>(-1)) {
    end = std::min(end, v.size());
    if (start >= end) {
        return {};
    }
    return v.subspan(start, end - start);
}

// le 는 int.from_bytes(v, "little") 입니다(8바이트까지).
// 슬라이스가 짧으면 짧은 대로 읽어야 Python 과 같은 opcode 가 나오므로 길이를 검사하지 않습니다.
inline std::uint64_t le(ByteView v) {
    std::uint64_t value = 0;
    for (std::size_t i = v.size(); i-- > 0;) {
        value = (value << 8) | v[i];
    }
    return value;
}

// le_at 은 v[offset:offset+size] 를 리틀 엔디언 정수로 읽습니다(struct.unpack_from 대응).
// 호출하는 곳이 길이를 먼저 확인하므로 범위 검사는 sub 의 잘림에 맡깁니다.
inline std::uint64_t le_at(ByteView v, std::size_t offset, std::size_t size) {
    return le(sub(v, offset, offset + size));
}

// equals 는 v 가 주어진 바이트들과 정확히 같은지 봅니다(Python bytes ==).
// 고정 머리·접미사 비교가 많아 리터럴 목록으로 쓰려고 둡니다.
inline bool equals(ByteView v, std::initializer_list<std::uint8_t> bytes) {
    return v.size() == bytes.size() && std::equal(v.begin(), v.end(), bytes.begin());
}

// equals 는 두 바이트열이 같은지 봅니다.
// 엔티티 표본·로스터 바이트 비교에 씁니다.
inline bool equals(ByteView a, ByteView b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

// starts_with 는 a 가 b 로 시작하는지 봅니다(Python bytes.startswith).
// 재전송 세그먼트의 앞부분 일치 검사에 씁니다.
inline bool starts_with(ByteView a, ByteView b) {
    return a.size() >= b.size() && std::equal(b.begin(), b.end(), a.begin());
}

// any_nonzero 는 Python any(v) 입니다.
// "꼬리가 모두 0" 같은 구조 검사가 많아 둡니다.
inline bool any_nonzero(ByteView v) {
    return std::any_of(v.begin(), v.end(), [](std::uint8_t b) { return b != 0; });
}

// zeros 는 Python `v == b"\0" * n` 처럼 v 가 길이 n 이고 모두 0 인지 봅니다.
// 길이까지 맞아야 하는 비교라(짧은 슬라이스는 불일치) 길이를 함께 받습니다.
inline bool zeros(ByteView v, std::size_t n) {
    return v.size() == n && !any_nonzero(v);
}

// contains_byte 는 Python `byte in v` 입니다.
// 문자열 칸에 NUL 이 있는지로 구조를 가르는 분기에 씁니다.
inline bool contains_byte(ByteView v, std::uint8_t byte) {
    return std::find(v.begin(), v.end(), byte) != v.end();
}

// to_hex 는 bytes.hex() 입니다(소문자, 구분자 없음).
// 레코드의 raw_hex 와 꼬리 바이트 표시가 Python 과 같은 문자열이어야 해서 둡니다.
inline std::string to_hex(ByteView v) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(v.size() * 2);
    for (std::uint8_t b : v) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 15]);
    }
    return out;
}

// from_hex 는 bytes.fromhex 입니다(공백 없는 짝수 길이 16진 문자열).
// 골든 데이터와 테스트가 바이트를 16진 문자열로 주고받아 둡니다. 형식이 틀리면 std::invalid_argument.
inline ByteVec from_hex(const std::string& text) {
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        throw std::invalid_argument("hex 문자 아님");
    };
    if (text.size() % 2) {
        throw std::invalid_argument("hex 길이가 홀수");
    }
    ByteVec out(text.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<std::uint8_t>(nibble(text[2 * i]) << 4 | nibble(text[2 * i + 1]));
    }
    return out;
}

}  // namespace pi::interpret::packet
