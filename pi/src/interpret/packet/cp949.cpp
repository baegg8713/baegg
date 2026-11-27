/*
 * [파일 개요] cp949.cpp — cp949 → UTF-8 변환 구현
 *
 * (앱으로서 설명) decode.cpp 가 패킷의 이름 칸(캐릭터·맵·말하기 본문)을 읽을 때 부르는 함수들의 본문이다.
 *   결과 문자열은 PacketEvent 의 fields(JSON)와 typed 사건에 실려 상태·UI 로 간다.
 *
 * (개발지식을 위한 설명) 구현 전략 = "표 하나 미리 만들기(lookup table)".
 *   1) 프로그램에서 처음 쓸 때 glibc 의 iconv 로 가능한 모든 2바이트 쌍(126×256개)을 변환해 표에 넣는다.
 *   2) 이후에는 바이트마다 표를 한 번 찾기만 한다(iconv 호출 비용 없음, 오류 위치도 Python 과 같게 계산 가능).
 *   iconv 는 POSIX 표준 문자 인코딩 변환 API(iconv_open → iconv → iconv_close)다.
 *   UTF-8 인코딩 규칙: 코드포인트 크기에 따라 1~4바이트. 첫 바이트의 상위 비트(0xxx/110x/1110/11110)가 길이를,
 *   나머지 바이트는 10xxxxxx 형태로 6비트씩 싣는다(append_utf8).
 */
#include "cp949.hpp"

#include <iconv.h>  // (개발지식을 위한 설명) glibc 의 문자 인코딩 변환 C API. 별도 라이브러리 링크 없이 glibc 에 포함되어 있다.

#include <array>
#include <cstdio>
#include <mutex>

namespace pi::interpret::packet {

namespace {  // (언어/문법 설명) 이름 없는 namespace: 안의 함수·변수는 이 .cpp 에서만 보인다(내부 링키지). 다른 파일과 이름이 겹쳐도 충돌하지 않는다.

// kLeadFirst 는 cp949 두 바이트 문자의 첫 바이트로 쓰일 수 있는 가장 작은 값입니다.
// 0x80·0xFF 는 Python cp949 표에 짝이 없으므로 표를 0x81..0xFE 만 둡니다(나머지는 모두 잘못된 바이트).
constexpr int kLeadFirst = 0x81;  // (언어/문법 설명) constexpr: 컴파일 시점에 값이 정해지는 상수. 배열 크기·템플릿 인자로도 쓸 수 있다.
constexpr int kLeadCount = 0xFE - 0x81 + 1;

// PairTable 은 (첫 바이트, 둘째 바이트) → 유니코드 코드포인트 표입니다(0 이면 짝이 없음).
// glibc iconv CP949 로 한 번 만들어 두고, 바이트마다 iconv 를 부르지 않고 Python 과 같은 위치에서 오류를 낸다.
// glibc CP949 와 Python cp949 의 두 바이트 대응표가 모든 쌍에서 같은 것을 확인했다(17048 개 유효 쌍).
// (언어/문법 설명) std::array<T, N> 은 크기가 고정된 배열(스택/정적 메모리). 이중 array 로 [lead][trail] 2차원 표를 만든다. char32_t 는 UTF-32 코드포인트 한 개를 담는 타입.
using PairTable = std::array<std::array<char32_t, 256>, kLeadCount>;

// build_table 은 iconv 로 모든 두 바이트 쌍을 변환해 PairTable 을 채웁니다.
// iconv 를 열 수 없으면 모든 쌍이 짝 없음이 되어 한글이 든 메시지는 오류로 기록된다(앱은 멈추지 않는다).
/*
 * (개발지식을 위한 설명) 모든 (lead, trail) 쌍을 2바이트 입력으로 iconv 에 넣고, 출력이 UTF-32LE 정확히 4바이트(=한 글자)일 때만 표에 기록한다.
 *   iconv(cd, nullptr, ...) 호출은 변환기 내부 상태를 초기화하는 관용 호출이다(앞 쌍의 실패가 다음 쌍에 영향을 주지 않게).
 *   출력 4바이트를 리틀 엔디언으로 조립해 코드포인트를 얻는다.
 */
PairTable build_table() {
    PairTable table{};  // (언어/문법 설명) {} 값 초기화: 모든 원소를 0 으로 채운다. 0 은 이 표에서 "짝 없음"을 뜻한다.
    iconv_t cd = iconv_open("UTF-32LE", "CP949");
    if (cd == reinterpret_cast<iconv_t>(-1)) {  // (언어/문법 설명) iconv_open 은 실패하면 (iconv_t)-1 을 돌려준다. reinterpret_cast 는 비트를 그대로 다른 포인터 타입으로 보는 변환.
        return table;
    }
    for (int lead = 0; lead < kLeadCount; ++lead) {
        for (int trail = 0; trail < 256; ++trail) {
            char input[2] = {static_cast<char>(lead + kLeadFirst), static_cast<char>(trail)};
            char output[16];
            char* in = input;
            char* out = output;
            std::size_t in_left = 2;
            std::size_t out_left = sizeof(output);
            iconv(cd, nullptr, nullptr, nullptr, nullptr);
            std::size_t result = iconv(cd, &in, &in_left, &out, &out_left);
            if (result == static_cast<std::size_t>(-1) || in_left != 0 || sizeof(output) - out_left != 4) {
                continue;
            }
            auto* bytes = reinterpret_cast<unsigned char*>(output);
            table[lead][trail] = static_cast<char32_t>(bytes[0] | bytes[1] << 8 | bytes[2] << 16 |
                                                       static_cast<std::uint32_t>(bytes[3]) << 24);
        }
    }
    iconv_close(cd);
    return table;
}

// table 은 처음 쓸 때 한 번만 만든 PairTable 을 돌려줍니다.
// 해석 스레드와 도구·테스트가 동시에 불러도 안전하게 하려고 함수 안 static 을 씁니다.
/*
 * (언어/문법 설명) 함수 안 static 지역 변수(Meyers singleton): 처음 이 함수가 불릴 때 한 번만 초기화된다.
 *   C++11 부터 이 초기화는 스레드 안전이 보장된다(여러 스레드가 동시에 처음 불러도 한 번만 build_table 이 돈다).
 *   const& 로 돌려줘 큰 표(약 128KB)를 복사하지 않는다.
 */
const PairTable& table() {
    static const PairTable instance = build_table();
    return instance;
}

// append_utf8 은 코드포인트 하나를 UTF-8 로 덧붙입니다.
// 표가 BMP 문자만 돌려주지만 경계를 지키려고 4바이트까지 다룹니다.
void append_utf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// decode 는 Python _codecs_kr cp949 디코더와 같은 순서로 바이트를 읽습니다.
// 0x80 미만은 그대로, 그 밖은 두 바이트를 표에서 찾는다. 남은 바이트가 하나면 "incomplete", 짝이 없으면 "illegal" 이고
// 둘 다 첫 바이트 하나만 오류 범위다(strict 는 예외, replace 는 U+FFFD 하나를 넣고 한 바이트 건너뜀).
/*
 * (개발지식을 위한 설명) 상태 기계처럼 i 를 앞으로 옮기며 읽는다:
 *   - 0x80 미만: ASCII → 그대로 1바이트.
 *   - 그 외: 다음 바이트가 없으면 incomplete, 표에 짝이 있으면 2바이트 소비, 없으면 illegal.
 *   - 오류일 때 strict 면 Python 과 똑같은 문구로 DecodeError, replace 면 U+FFFD 를 넣고 1바이트만 건너뛴다
 *     (Python 이 그렇게 하므로 결과 문자열 길이·내용이 같아진다).
 */
std::string decode(ByteView raw, bool strict) {
    const PairTable& pairs = table();
    std::string out;
    out.reserve(raw.size() * 2);
    std::size_t i = 0;
    while (i < raw.size()) {
        std::uint8_t c = raw[i];
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        const char* reason = nullptr;  // (언어/문법 설명) nullptr 는 C++11 의 널 포인터 리터럴(NULL·0 대신, 타입이 분명하다).
        if (i + 1 >= raw.size()) {
            reason = "incomplete multibyte sequence";
        } else if (c >= kLeadFirst && c < kLeadFirst + kLeadCount && pairs[c - kLeadFirst][raw[i + 1]] != 0) {
            append_utf8(out, pairs[c - kLeadFirst][raw[i + 1]]);
            i += 2;
            continue;
        } else {
            reason = "illegal multibyte sequence";
        }
        if (strict) {
            char message[160];
            // (언어/문법 설명) snprintf 는 버퍼 크기를 넘지 않게 서식 문자열을 채운다. %02x 는 두 자리 16진, %zu 는 size_t.
            std::snprintf(message, sizeof(message), "'cp949' codec can't decode byte 0x%02x in position %zu: %s",
                          c, i, reason);
            throw DecodeError(message);
        }
        append_utf8(out, 0xFFFD);
        ++i;
    }
    return out;
}

// before_nul 은 raw.split(b"\0", 1)[0] 입니다.
// 고정 길이 이름 칸은 NUL 뒤에 쓰레기 바이트가 남을 수 있어 NUL 앞까지만 읽습니다.
ByteView before_nul(ByteView raw) {
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == 0) {
            return raw.first(i);  // (언어/문법 설명) span::first(n): 앞 n 개만 가리키는 부분 뷰.
        }
    }
    return raw;
}

}  // namespace

// (앱으로서 설명) 아래 네 함수는 공개 API 로, 같은 decode 를 strict/replace 와 NUL 자르기 조합으로 감싼 얇은 래퍼다.
std::string cp949_strict(ByteView raw) { return decode(raw, true); }

std::string cp949_replace(ByteView raw) { return decode(raw, false); }

std::string strict_text(ByteView raw) { return cp949_strict(before_nul(raw)); }

std::string c949(ByteView raw) { return cp949_replace(before_nul(raw)); }

}  // namespace pi::interpret::packet
