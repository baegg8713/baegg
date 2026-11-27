/*
 * [파일 개요] bytes.hpp — 패킷 해석 계층 전체가 쓰는 "바이트열 다루기" 도구 모음
 *
 * (앱으로서 설명) 노트북의 거상 클라이언트가 서버와 주고받는 TCP 바이트를 Pi 가 캡처하면,
 *   monitor_decoder.cpp(재조립·메시지 경계) → decode.cpp(opcode 별 해석) → evidence.cpp(교차 확인)
 *   순서로 의미를 찾는다. 이 세 파일 모두가 "몇 번째 바이트부터 몇 바이트를 정수로 읽기",
 *   "앞부분이 이 바이트들과 같은가" 같은 일을 수백 번 하므로 그 동작을 여기 한곳에 모았다.
 *
 * (개발지식을 위한 설명) 이 C++ 판은 옛 Python 판(legacy/packet_monitor_core.py)을 그대로 옮긴 것이고,
 *   tests/data/packet 의 골든 데이터로 "Python 과 결과가 한 글자도 같은지" 검사한다.
 *   Python 의 bytes 슬라이스(v[a:b])는 범위를 넘어도 예외 없이 짧은 결과를 주는데, C++ 의 span::subspan 은
 *   범위를 넘으면 미정의 동작이다. 그래서 sub() 같은 "Python 의미를 흉내 내는" 함수를 만들어 둔 것이다.
 *   엔디언(endianness): 여러 바이트 정수를 메모리에 어떤 순서로 두는가. 리틀 엔디언은 낮은 자리 바이트가 먼저 온다
 *   (0x1234 → 34 12). 거상 프로토콜은 리틀 엔디언이다.
 *
 * (언어/문법 설명) 헤더에 함수 본문을 두려면 inline 을 붙인다. 여러 .cpp 가 이 헤더를 include 해도
 *   "같은 함수가 여러 번 정의됨" 링크 오류가 나지 않게 하는 키워드다(ODR: One Definition Rule 예외).
 */
// 패킷 해석에서 쓰는 바이트열 도구입니다(Python bytes 슬라이스·int.from_bytes·struct.unpack_from 대응).
// 원본 Python 이 슬라이스 범위를 넘어도 짧은 결과를 돌려주는 동작에 기대는 곳이 많아, 같은 의미를 한곳에 모아 옮깁니다.
#pragma once  // (언어/문법 설명) #pragma once: 같은 번역 단위에서 이 헤더를 두 번 include 해도 한 번만 읽게 한다(include guard 대용).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace pi::interpret::packet {  // (언어/문법 설명) C++17 중첩 namespace 축약 문법. namespace pi { namespace interpret { namespace packet { 과 같다.

// ByteView 는 복사 없이 읽는 바이트열 조각입니다.
// 메시지 본문을 여러 번 잘라 읽으므로 vector 복사 대신 span 을 넘깁니다.
/*
 * (개발지식을 위한 설명) std::span 은 "어딘가에 있는 연속 메모리"를 (포인터, 길이) 두 값으로 가리키는 뷰다.
 *   데이터를 소유하지 않으므로 복사 비용이 없고, 원본(vector 등)이 살아 있는 동안만 유효하다(댕글링 주의).
 * (언어/문법 설명) using 별칭 = 타입; 은 typedef 의 현대식 문법. std::uint8_t 는 <cstdint> 의 부호 없는 8비트 정수.
 *   const std::uint8_t 이므로 span 을 통해 바이트를 고칠 수 없다(읽기 전용 뷰).
 */
using ByteView = std::span<const std::uint8_t>;

// ByteVec 은 소유하는 바이트열입니다.
// 재조립 버퍼·메시지 원본처럼 원래 패킷보다 오래 살아야 하는 값에 씁니다.
// (언어/문법 설명) std::vector 는 힙에 연속 배열을 소유하는 가변 길이 컨테이너. 소멸할 때 메모리를 스스로 해제한다(RAII).
using ByteVec = std::vector<std::uint8_t>;

// DecodeError 는 Python 해석기의 ValueError(UnicodeDecodeError 포함)에 해당하는 해석 실패입니다.
// MonitorDecoder.drain 이 이 예외만 잡아 decode_error 레코드로 남기고, 다른 예외는 캡처를 멈추게 하려고 따로 둡니다.
/*
 * (앱으로서 설명) "이 메시지는 구조가 예상과 달라 해석할 수 없다"를 뜻하는 예외. MonitorDecoder::drain 이 이것만 잡아
 *   status=decoded 대신 decode_error 레코드로 바꾸고 캡처는 계속한다. 다른 종류의 예외는 디코더가 망가졌다는 뜻이라
 *   PacketInterpreter 가 PacketDecodeFailed 를 보내 캡처를 멈춘다(예외 종류로 "계속할지"를 가른다).
 * (언어/문법 설명) public std::runtime_error 상속: what() 으로 메시지를 돌려주는 표준 예외 계층을 그대로 쓴다.
 */
class DecodeError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;  // (언어/문법 설명) 상속 생성자: 부모의 생성자(문자열 받는 것)를 그대로 물려받아 DecodeError("...") 로 만들 수 있게 한다.
};

// sub 는 Python 의 v[start:end] 처럼 범위를 넘으면 잘라 낸 조각을 돌려줍니다.
// 원본 해석이 짧은 메시지에서도 슬라이스 비교로 조용히 불일치를 내므로, 예외 없이 같은 결과를 내야 합니다.
/*
 * (개발지식을 위한 설명) Python v[start:end] 와 같다. end 를 길이로 자르고, start >= end 면 빈 조각을 준다.
 *   그래서 "길이 검사를 깜빡해도 범위 밖을 읽지 않는" 안전장치 역할도 한다.
 * (언어/문법 설명) end 의 기본 인자 static_cast<std::size_t>(-1) 은 size_t 의 최댓값(모든 비트 1)이다.
 *   부호 없는 정수로 -1 을 바꾸면 2^64-1 이 되는 것을 이용한 관용구로, "끝까지"를 뜻한다.
 */
inline ByteView sub(ByteView v, std::size_t start, std::size_t end = static_cast<std::size_t>(-1)) {
    end = std::min(end, v.size());  // (언어/문법 설명) std::min 은 <algorithm> 의 두 값 중 작은 값. 두 인자 타입이 정확히 같아야 한다(size_t).
    if (start >= end) {
        return {};
    }
    return v.subspan(start, end - start);  // (언어/문법 설명) subspan(offset, count): 같은 메모리의 부분 뷰를 만든다. 복사가 없다.
}

// le 는 int.from_bytes(v, "little") 입니다(8바이트까지).
// 슬라이스가 짧으면 짧은 대로 읽어야 Python 과 같은 opcode 가 나오므로 길이를 검사하지 않습니다.
/*
 * (개발지식을 위한 설명) 리틀 엔디언 해석: 마지막 바이트(가장 높은 자리)부터 읽으며 왼쪽으로 8비트씩 밀고 OR 한다.
 *   예) 바이트 [0x34, 0x12] → (0x12 << 8) | 0x34 = 0x1234.
 */
inline std::uint64_t le(ByteView v) {
    std::uint64_t value = 0;
    for (std::size_t i = v.size(); i-- > 0;) {  // (언어/문법 설명) 부호 없는 인덱스로 거꾸로 도는 관용구. i-- > 0 은 비교 뒤 감소하므로 v.size()-1 … 0 을 돈다(i >= 0 은 size_t 에서 항상 참이라 쓸 수 없다).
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
// (언어/문법 설명) std::initializer_list 를 받으면 호출하는 쪽에서 equals(v, {0x01, 0x00}) 처럼 중괄호 목록을 바로 넘길 수 있다.
inline bool equals(ByteView v, std::initializer_list<std::uint8_t> bytes) {
    return v.size() == bytes.size() && std::equal(v.begin(), v.end(), bytes.begin());  // (언어/문법 설명) std::equal(first1, last1, first2): 두 범위를 원소별로 비교. 길이를 먼저 확인해야 두 번째 범위를 넘어 읽지 않는다.
}

// equals 는 두 바이트열이 같은지 봅니다.
// 엔티티 표본·로스터 바이트 비교에 씁니다.
// (언어/문법 설명) 같은 이름 equals 의 오버로드(overload). 인자 타입으로 컴파일러가 어느 쪽을 부를지 고른다.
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
    return std::any_of(v.begin(), v.end(), [](std::uint8_t b) { return b != 0; });  // (언어/문법 설명) [](…){…} 는 람다(이름 없는 함수 객체). any_of 는 하나라도 조건을 만족하면 true.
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
    static const char* digits = "0123456789abcdef";  // (언어/문법 설명) 함수 안 static 변수는 프로그램 전체에서 한 번만 초기화된다. 문자열 리터럴을 가리키는 포인터라 비용이 거의 없다.
    std::string out;
    out.reserve(v.size() * 2);  // (개발지식을 위한 설명) 결과 길이를 미리 알면 reserve 로 한 번에 메모리를 잡아 push_back 마다 재할당하지 않게 한다.
    for (std::uint8_t b : v) {
        out.push_back(digits[b >> 4]);  // (언어/문법 설명) b >> 4 는 상위 4비트(니블), b & 15(0x0F)는 하위 4비트. 한 바이트 = 16진 두 글자.
        out.push_back(digits[b & 15]);
    }
    return out;
}

// from_hex 는 bytes.fromhex 입니다(공백 없는 짝수 길이 16진 문자열).
// 골든 데이터와 테스트가 바이트를 16진 문자열로 주고받아 둡니다. 형식이 틀리면 std::invalid_argument.
inline ByteVec from_hex(const std::string& text) {
    auto nibble = [](char c) -> int {  // (언어/문법 설명) -> int 는 람다의 반환 타입을 명시하는 후행 반환 타입 문법. auto 로 람다 객체를 변수에 담는다.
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
        out[i] = static_cast<std::uint8_t>(nibble(text[2 * i]) << 4 | nibble(text[2 * i + 1]));  // (언어/문법 설명) 연산자 우선순위: << 가 | 보다 먼저라 (상위니블<<4) | 하위니블 이 된다. static_cast 는 명시적 타입 변환.
    }
    return out;
}

}  // namespace pi::interpret::packet
