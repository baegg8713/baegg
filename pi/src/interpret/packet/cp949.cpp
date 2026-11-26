#include "cp949.hpp"

#include <iconv.h>

#include <array>
#include <cstdio>
#include <mutex>

namespace pi::interpret::packet {

namespace {

// kLeadFirst 는 cp949 두 바이트 문자의 첫 바이트로 쓰일 수 있는 가장 작은 값입니다.
// 0x80·0xFF 는 Python cp949 표에 짝이 없으므로 표를 0x81..0xFE 만 둡니다(나머지는 모두 잘못된 바이트).
constexpr int kLeadFirst = 0x81;
constexpr int kLeadCount = 0xFE - 0x81 + 1;

// PairTable 은 (첫 바이트, 둘째 바이트) → 유니코드 코드포인트 표입니다(0 이면 짝이 없음).
// glibc iconv CP949 로 한 번 만들어 두고, 바이트마다 iconv 를 부르지 않고 Python 과 같은 위치에서 오류를 낸다.
// glibc CP949 와 Python cp949 의 두 바이트 대응표가 모든 쌍에서 같은 것을 확인했다(17048 개 유효 쌍).
using PairTable = std::array<std::array<char32_t, 256>, kLeadCount>;

// build_table 은 iconv 로 모든 두 바이트 쌍을 변환해 PairTable 을 채웁니다.
// iconv 를 열 수 없으면 모든 쌍이 짝 없음이 되어 한글이 든 메시지는 오류로 기록된다(앱은 멈추지 않는다).
PairTable build_table() {
    PairTable table{};
    iconv_t cd = iconv_open("UTF-32LE", "CP949");
    if (cd == reinterpret_cast<iconv_t>(-1)) {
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
        const char* reason = nullptr;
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
            return raw.first(i);
        }
    }
    return raw;
}

}  // namespace

std::string cp949_strict(ByteView raw) { return decode(raw, true); }

std::string cp949_replace(ByteView raw) { return decode(raw, false); }

std::string strict_text(ByteView raw) { return cp949_strict(before_nul(raw)); }

std::string c949(ByteView raw) { return cp949_replace(before_nul(raw)); }

}  // namespace pi::interpret::packet
