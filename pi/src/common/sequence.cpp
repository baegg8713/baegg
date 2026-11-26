// 시퀀스 검증·인코딩 구현입니다(common/sequence.hpp).
// 규칙과 오류 문장은 legacy/hid_sequence.py(validate_sequence 등)와 한 글자까지 같아야 한다.
// 판단 계층이 보여 주는 오류와 기록이 Python 판과 같아야 하고, tests/golden/sequence.py 가 만든 골든과 비교하기 때문이다.
// Python 의 str 동작(repr, strip, lower, len)을 흉내 내는 작은 UTF-8 도구를 이 파일 안에 둔다.
#include "common/sequence.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

namespace pi::common {
namespace {

// ------------------------------------------------------------------ 키 표 (hid_sequence.py 와 같다)

// kKeys 는 시퀀스 키 이름(소문자) → USB HID Keyboard 페이지 usage ID 입니다.
// 보고서에는 문자가 아니라 키 위치 번호가 실리므로 이름을 번호로 바꿔야 한다.
// LETTER a..z → 4..29, DIGIT 1..9 → 30..38·0 → 39, SPECIAL(Shift 없는 US 기호), 이름 붙은 특수 키.
const std::map<std::string, std::uint8_t>& keys_table() {
    static const std::map<std::string, std::uint8_t> table = [] {
        std::map<std::string, std::uint8_t> t;
        for (int i = 0; i < 26; ++i) t[std::string(1, static_cast<char>('a' + i))] = static_cast<std::uint8_t>(4 + i);
        for (int i = 0; i < 10; ++i)
            t[std::string(1, static_cast<char>('0' + i))] = static_cast<std::uint8_t>(i == 0 ? 39 : 29 + i);
        const std::pair<const char*, int> special[] = {
            {" ", 44}, {"\n", 40}, {"-", 45}, {"=", 46}, {"[", 47}, {"]", 48},
            {"\\", 49}, {";", 51}, {"'", 52}, {"`", 53}, {",", 54}, {".", 55}, {"/", 56}};
        for (const auto& [name, usage] : special) t[name] = static_cast<std::uint8_t>(usage);
        const std::pair<const char*, int> named[] = {
            {"enter", 40}, {"return", 40}, {"esc", 41}, {"escape", 41}, {"backspace", 42},
            {"tab", 43}, {"space", 44}, {"delete", 76}, {"up", 82}, {"down", 81},
            {"left", 80}, {"right", 79}, {"home", 74}, {"end", 77},
            {"pageup", 75}, {"pagedown", 78}, {"f1", 58}, {"f2", 59}, {"f3", 60},
            {"f4", 61}, {"f5", 62}, {"f6", 63}, {"f7", 64}, {"f8", 65}, {"f9", 66},
            {"f10", 67}, {"f11", 68}, {"f12", 69}};
        for (const auto& [name, usage] : named) t[name] = static_cast<std::uint8_t>(usage);
        return t;
    }();
    return table;
}

// kMods 는 수정키 이름 → 키보드 보고서 첫 바이트 비트입니다(Ctrl=1, Shift=2, Alt=4, GUI=8).
// 수정키는 6개 키 칸이 아니라 이 비트로만 보내야 호스트가 조합키로 인식한다.
const std::map<std::string, std::uint8_t> kMods{
    {"ctrl", 1}, {"control", 1}, {"shift", 2}, {"alt", 4}, {"win", 8}, {"meta", 8}};

// shifted_base 는 Shift 와 함께 눌러야 나오는 US 기호의 기본 문자를 돌려줍니다(없으면 0).
// 기호마다 usage 를 따로 두지 않고 기본 문자의 usage + Shift 로 만들기 때문이다(Python SHIFTED).
char shifted_base(char32_t ch) {
    static const std::map<char32_t, char> table{
        {U'!', '1'}, {U'@', '2'}, {U'#', '3'}, {U'$', '4'}, {U'%', '5'}, {U'^', '6'},
        {U'&', '7'}, {U'*', '8'}, {U'(', '9'}, {U')', '0'}, {U'_', '-'}, {U'+', '='},
        {U'{', '['}, {U'}', ']'}, {U'|', '\\'}, {U':', ';'}, {U'"', '\''}, {U'~', '`'},
        {U'<', ','}, {U'>', '.'}, {U'?', '/'}};
    const auto found = table.find(ch);
    return found == table.end() ? 0 : found->second;
}

// ko_jamo 는 한글 호환 자모 → 두벌식 키 글자열입니다(대문자는 Shift+키). 없으면 nullptr.
// HID 로는 글자를 보낼 수 없어 IME 가 조합하도록 자모 키를 차례로 눌러야 한다(Python KO_JAMO).
const char* ko_jamo(char32_t ch) {
    static const std::map<char32_t, const char*> table{
        {U'ㄱ', "r"}, {U'ㄲ', "R"}, {U'ㄴ', "s"}, {U'ㄷ', "e"}, {U'ㄸ', "E"}, {U'ㄹ', "f"}, {U'ㅁ', "a"},
        {U'ㅂ', "q"}, {U'ㅃ', "Q"}, {U'ㅅ', "t"}, {U'ㅆ', "T"}, {U'ㅇ', "d"}, {U'ㅈ', "w"}, {U'ㅉ', "W"},
        {U'ㅊ', "c"}, {U'ㅋ', "z"}, {U'ㅌ', "x"}, {U'ㅍ', "v"}, {U'ㅎ', "g"},
        {U'ㅏ', "k"}, {U'ㅐ', "o"}, {U'ㅑ', "i"}, {U'ㅒ', "O"}, {U'ㅓ', "j"}, {U'ㅔ', "p"}, {U'ㅕ', "u"},
        {U'ㅖ', "P"}, {U'ㅗ', "h"}, {U'ㅘ', "hk"}, {U'ㅙ', "ho"}, {U'ㅚ', "hl"}, {U'ㅛ', "y"}, {U'ㅜ', "n"},
        {U'ㅝ', "nj"}, {U'ㅞ', "np"}, {U'ㅟ', "nl"}, {U'ㅠ', "b"}, {U'ㅡ', "m"}, {U'ㅢ', "ml"}, {U'ㅣ', "l"},
        {U'ㄳ', "rt"}, {U'ㄵ', "sw"}, {U'ㄶ', "sg"}, {U'ㄺ', "fr"}, {U'ㄻ', "fa"}, {U'ㄼ', "fq"},
        {U'ㄽ', "ft"}, {U'ㄾ', "fx"}, {U'ㄿ', "fv"}, {U'ㅀ', "fg"}, {U'ㅄ', "qt"}};
    const auto found = table.find(ch);
    return found == table.end() ? nullptr : found->second;
}

// kCho·kJung·kJong 은 한글 음절 분해용 초성(19)·중성(21)·종성(28, 첫 칸은 받침 없음 0) 순서표입니다.
// 순서가 유니코드 표준 배치와 같아야 (음절-0xAC00) 의 몫·나머지로 자모를 찾을 수 있다.
constexpr char32_t kCho[19] = {U'ㄱ', U'ㄲ', U'ㄴ', U'ㄷ', U'ㄸ', U'ㄹ', U'ㅁ', U'ㅂ', U'ㅃ', U'ㅅ',
                               U'ㅆ', U'ㅇ', U'ㅈ', U'ㅉ', U'ㅊ', U'ㅋ', U'ㅌ', U'ㅍ', U'ㅎ'};
constexpr char32_t kJung[21] = {U'ㅏ', U'ㅐ', U'ㅑ', U'ㅒ', U'ㅓ', U'ㅔ', U'ㅕ', U'ㅖ', U'ㅗ', U'ㅘ', U'ㅙ',
                                U'ㅚ', U'ㅛ', U'ㅜ', U'ㅝ', U'ㅞ', U'ㅟ', U'ㅠ', U'ㅡ', U'ㅢ', U'ㅣ'};
constexpr char32_t kJong[28] = {0,     U'ㄱ', U'ㄲ', U'ㄳ', U'ㄴ', U'ㄵ', U'ㄶ', U'ㄷ', U'ㄹ', U'ㄺ',
                                U'ㄻ', U'ㄼ', U'ㄽ', U'ㄾ', U'ㄿ', U'ㅀ', U'ㅁ', U'ㅂ', U'ㅄ', U'ㅅ',
                                U'ㅆ', U'ㅇ', U'ㅈ', U'ㅊ', U'ㅋ', U'ㅌ', U'ㅍ', U'ㅎ'};

// kButtons 는 시퀀스 버튼 번호·이름 → HID 마우스 버튼 비트입니다(1=오른쪽→2, 2=왼쪽→1, 3=가운데→4).
// 시퀀스 번호는 이 앱의 약속이고 HID 비트 순서와 달라 이곳 한 군데에서만 바꾼다(Python BUTTONS).
std::optional<std::uint8_t> button_bits(const Json& value) {
    if (value.is_number_integer()) {
        if (value.is_number_unsigned()) {
            const auto v = value.get<std::uint64_t>();
            if (v == 1) return 2;
            if (v == 2) return 1;
            if (v == 3) return 4;
            return std::nullopt;
        }
        const auto v = value.get<std::int64_t>();
        if (v == 1) return 2;
        if (v == 2) return 1;
        if (v == 3) return 4;
        return std::nullopt;
    }
    if (value.is_string()) {
        const auto& s = value.get_ref<const std::string&>();
        if (s == "right") return 2;
        if (s == "left") return 1;
        if (s == "middle") return 4;
    }
    return std::nullopt;
}

// ------------------------------------------------------------------ Python str 흉내

// decode 는 UTF-8 바이트열을 코드 포인트 목록으로 바꿉니다.
// Python 의 len·문자 순회가 코드 포인트 단위라서 같은 단위로 세야 2000자 제한이 같아진다.
// nlohmann 이 파싱한 문자열은 유효한 UTF-8 이라 잘못된 바이트는 U+FFFD 로만 바꾼다.
std::u32string decode(std::string_view text) {
    std::u32string out;
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        int extra = 0;
        char32_t cp = 0;
        if (c < 0x80) { cp = c; }
        else if ((c >> 5) == 0x6) { cp = c & 0x1f; extra = 1; }
        else if ((c >> 4) == 0xe) { cp = c & 0x0f; extra = 2; }
        else if ((c >> 3) == 0x1e) { cp = c & 0x07; extra = 3; }
        else { out.push_back(0xfffd); ++i; continue; }
        bool bad = false;
        for (int k = 1; k <= extra; ++k) {
            if (i + k >= text.size() || (static_cast<unsigned char>(text[i + k]) >> 6) != 0x2) { bad = true; break; }
            cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3f);
        }
        if (bad) { out.push_back(0xfffd); ++i; continue; }
        out.push_back(cp);
        i += extra + 1;
    }
    return out;
}

// encode 는 코드 포인트 목록을 UTF-8 로 되돌립니다.
// 오류 문장에 넣는 repr 결과를 std::string(UTF-8) 예외 메시지로 만들기 위해 필요하다.
std::string encode(std::u32string_view text) {
    std::string out;
    for (char32_t cp : text) {
        if (cp < 0x80) out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        }
    }
    return out;
}

// is_space 는 Python str.isspace() 와 같은 공백인지 돌려줍니다.
// _parse_combo 의 strip() 이 ASCII 공백만이 아니라 유니코드 공백(전각 공백 등)도 지우기 때문이다.
bool is_space(char32_t cp) {
    return (cp >= 0x09 && cp <= 0x0d) || (cp >= 0x1c && cp <= 0x20) || cp == 0x85 || cp == 0xa0 ||
           cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200a) || cp == 0x2028 || cp == 0x2029 || cp == 0x202f ||
           cp == 0x205f || cp == 0x3000;
}

// to_lower 는 Python str.lower() 를 이 앱에 필요한 범위에서 흉내 냅니다.
// 키 이름 비교와 "Unknown key" 오류 문장이 Python 과 같아야 하기 때문이다.
// 범위: ASCII, Latin-1, Latin Extended-A(짝·홀 쌍), 그리스어, 키릴 문자, KELVIN SIGN(U+212A→'k', Python 이 'k' 로 받아들인다).
// 그 밖의 대소문자(터키어 İ 처럼 한 글자가 두 글자가 되는 경우 등)는 다루지 않는다.
char32_t to_lower(char32_t cp) {
    if (cp >= U'A' && cp <= U'Z') return cp + 32;
    if (cp < 0x80) return cp;
    if ((cp >= 0xc0 && cp <= 0xde) && cp != 0xd7) return cp + 32;
    if (cp >= 0x100 && cp <= 0x137 && cp % 2 == 0 && cp != 0x130) return cp + 1;
    if (cp >= 0x139 && cp <= 0x148 && cp % 2 == 1) return cp + 1;
    if (cp >= 0x14a && cp <= 0x177 && cp % 2 == 0) return cp + 1;
    if (cp == 0x178) return 0xff;
    if (cp == 0x179 || cp == 0x17b || cp == 0x17d) return cp + 1;
    if (cp >= 0x391 && cp <= 0x3a9 && cp != 0x3a2) return cp + 32;
    if (cp >= 0x410 && cp <= 0x42f) return cp + 32;
    if (cp >= 0x400 && cp <= 0x40f) return cp + 80;
    if (cp == 0x212a) return U'k';
    if (cp == 0x212b) return 0xe5;
    if (cp == 0x2126) return 0x3c9;
    return cp;
}

// is_printable 은 Python str.isprintable() 을 근사합니다(repr 이 이스케이프하지 않는 글자인지).
// 오류 문장의 {ch!r} 이 Python 과 같아야 하기 때문이다. 제어 문자(Cc)·서식(Cf)·공백 구분자(Zs, 스페이스 제외)·
// 줄·문단 구분자·서로게이트·사용자 영역·비문자를 이스케이프 대상으로 본다. 미할당(Cn) 전체는 다루지 않는다.
bool is_printable(char32_t cp) {
    if (cp < 0x20 || (cp >= 0x7f && cp <= 0xa0)) return false;
    if (cp == 0xad || (cp >= 0x600 && cp <= 0x605) || cp == 0x61c || cp == 0x6dd || cp == 0x70f || cp == 0x180e ||
        cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200f) || (cp >= 0x2028 && cp <= 0x202f) ||
        (cp >= 0x205f && cp <= 0x2064) || (cp >= 0x2066 && cp <= 0x206f) || cp == 0x3000 || cp == 0xfeff ||
        (cp >= 0xfff9 && cp <= 0xfffb) || cp == 0xfffe || cp == 0xffff || (cp >= 0xd800 && cp <= 0xf8ff) ||
        cp == 0x110bd || (cp >= 0x1d173 && cp <= 0x1d17a) || cp == 0xe0001 || (cp >= 0xe0020 && cp <= 0xe007f) ||
        cp >= 0xf0000)
        return false;
    return true;
}

// py_repr 은 Python repr(str) 과 같은 따옴표·이스케이프 문자열을 만듭니다.
// "unknown command 'x'" 같은 오류 문장이 Python 판과 글자까지 같아야 하기 때문이다.
// 따옴표: ' 가 있고 " 가 없으면 ", 아니면 ' 이고 그 따옴표만 \ 로 막는다. \t \n \r, 나머지 비출력 글자는 \xNN·\uNNNN·\UNNNNNNNN.
std::string py_repr(std::u32string_view text) {
    const bool has_single = text.find(U'\'') != std::u32string_view::npos;
    const bool has_double = text.find(U'"') != std::u32string_view::npos;
    const char32_t quote = (has_single && !has_double) ? U'"' : U'\'';
    std::u32string out;
    out.push_back(quote);
    char buffer[16];
    for (char32_t cp : text) {
        if (cp == quote || cp == U'\\') { out.push_back(U'\\'); out.push_back(cp); }
        else if (cp == U'\t') out += U"\\t";
        else if (cp == U'\n') out += U"\\n";
        else if (cp == U'\r') out += U"\\r";
        else if (!is_printable(cp)) {
            if (cp < 0x100) std::snprintf(buffer, sizeof buffer, "\\x%02x", static_cast<unsigned>(cp));
            else if (cp < 0x10000) std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(cp));
            else std::snprintf(buffer, sizeof buffer, "\\U%08x", static_cast<unsigned>(cp));
            for (const char* p = buffer; *p; ++p) out.push_back(static_cast<char32_t>(*p));
        } else out.push_back(cp);
    }
    out.push_back(quote);
    return encode(out);
}

// py_repr_utf8 은 UTF-8 문자열의 Python repr 입니다(py_repr 의 편의 함수).
// 키 이름·명령 이름은 UTF-8 로 들고 있으므로 호출하는 쪽에서 매번 decode 하지 않게 한다.
std::string py_repr_utf8(std::string_view text) { return py_repr(decode(text)); }

// ------------------------------------------------------------------ 인코딩

// Stroke 는 키 입력 한 번(수정키 비트, usage)입니다.
// keyboard_string 의 글자마다 이 목록을 미리 만들어 둬, 지원하지 않는 글자를 실행 전에 잡는다.
using Stroke = std::pair<std::uint8_t, std::uint8_t>;

// encode_ascii_char 는 US 배열 문자 하나를 (수정키, usage) 로 바꿉니다(Python _encode_ascii_char).
// Shift 가 필요한 기호·대문자는 수정키 2 로 표현해 한 번의 키 누름으로 보낸다. 지원하지 않으면 SequenceError.
Stroke encode_ascii_char(char32_t ch) {
    const auto& keys = keys_table();
    if (ch >= U'a' && ch <= U'z') return {0, keys.at(std::string(1, static_cast<char>(ch)))};
    // DIGIT·SPECIAL 은 한 바이트 ASCII 라 그대로 표를 찾는다(LETTER 는 위에서 처리했다).
    if (ch < 0x80 && ch != 0) {
        const std::string key(1, static_cast<char>(ch));
        const bool digit = ch >= U'0' && ch <= U'9';
        const bool special = std::string_view(" \n-=[]\\;'`,./").find(static_cast<char>(ch)) != std::string_view::npos;
        if (digit || special) return {0, keys.at(key)};
    }
    if (const char base = shifted_base(ch)) return {2, keys.at(std::string(1, base))};
    if (ch >= U'A' && ch <= U'Z') return {2, keys.at(std::string(1, static_cast<char>(ch + 32)))};
    throw SequenceError("Unsupported character " + py_repr(std::u32string(1, ch)) +
                        "; set layout=\"ko_2set\" for Korean");
}

// ko_strokes 는 한글 음절·자모 하나를 두벌식 키 입력 목록으로 바꿉니다(Python _ko_strokes).
// 음절: n = 음절-0xAC00(0..11171), 초성 n/588, 중성 (n%588)/28, 종성 n%28(0 은 받침 없음).
// 숫자와 일부 기호(' .,!?\n-')는 한글 모드에서도 그대로 나오므로 US 인코딩을 쓴다.
std::vector<Stroke> ko_strokes(char32_t ch) {
    std::string keys;
    const long n = static_cast<long>(ch) - 0xAC00;
    if (n >= 0 && n < 11172) {
        keys += ko_jamo(kCho[n / 588]);
        keys += ko_jamo(kJung[(n % 588) / 28]);
        if (const char32_t jong = kJong[n % 28]) keys += ko_jamo(jong);
    } else if (const char* jamo = ko_jamo(ch)) {
        keys = jamo;
    } else if (ch < 0x80 && ((ch >= U'0' && ch <= U'9') || std::u32string_view(U" .,!?\n-").find(ch) != std::u32string_view::npos)) {
        return {encode_ascii_char(ch)};
    } else {
        throw SequenceError("Unsupported Korean-layout character " + py_repr(std::u32string(1, ch)));
    }
    std::vector<Stroke> out;
    for (char key : keys) out.push_back(encode_ascii_char(static_cast<char32_t>(key)));
    return out;
}

// plain_int 는 JSON 값이 bool 이 아닌 정수이고 int64 로 담기는지 돌려줍니다(Python _plain_int).
// true·1.0 이 좌표·밀리초로 통과하지 않게 한다. uint64 를 넘는 큰 정수는 nlohmann 이 실수로 읽으므로 여기서 걸러지고,
// Python 에서는 범위 검사로 걸러지는데 두 경우 모두 같은 오류 문장이 나간다.
std::optional<std::int64_t> plain_int(const Json& value) {
    if (!value.is_number_integer()) return std::nullopt;
    if (value.is_number_unsigned()) {
        const auto v = value.get<std::uint64_t>();
        if (v > static_cast<std::uint64_t>(INT64_MAX)) return INT64_MAX;  // 어떤 범위 검사도 통과하지 못하는 값
        return static_cast<std::int64_t>(v);
    }
    return value.get<std::int64_t>();
}

// step_error 는 "step {i}: ..." 형식의 SequenceError 를 만듭니다.
// 대부분의 오류가 같은 접두어를 쓰므로 문장 조립을 한 곳에 둔다.
SequenceError step_error(std::size_t index, const std::string& message) {
    return SequenceError("step " + std::to_string(index) + ": " + message);
}

}  // namespace

// parse_combo 는 Python _parse_combo 와 같은 규칙으로 조합 문자열을 나눕니다.
// '+' 로 나눈 조각마다 strip·lower 를 하고, 빈 조각이 있으면 'Empty key combination', 같은 키는 한 번만 넣는다.
KeyCombo parse_combo(const std::string& text) {
    std::vector<std::u32string> pieces;
    {
        const auto chars = decode(text);
        std::u32string current;
        for (char32_t cp : chars) {
            if (cp == U'+') { pieces.push_back(current); current.clear(); }
            else current.push_back(cp);
        }
        pieces.push_back(current);
    }
    for (auto& piece : pieces) {
        std::size_t begin = 0, end = piece.size();
        while (begin < end && is_space(piece[begin])) ++begin;
        while (end > begin && is_space(piece[end - 1])) --end;
        piece = piece.substr(begin, end - begin);
        for (auto& cp : piece) cp = to_lower(cp);
    }
    if (std::any_of(pieces.begin(), pieces.end(), [](const auto& p) { return p.empty(); }))
        throw SequenceError("Empty key combination");
    KeyCombo combo;
    const auto& keys = keys_table();
    for (const auto& piece : pieces) {
        const auto name = encode(piece);
        if (const auto mod = kMods.find(name); mod != kMods.end()) {
            combo.modifiers |= mod->second;
        } else if (const auto key = keys.find(name); key != keys.end()) {
            if (std::find(combo.keys.begin(), combo.keys.end(), key->second) == combo.keys.end())
                combo.keys.push_back(key->second);
        } else {
            throw SequenceError("Unknown key " + py_repr(piece));
        }
    }
    if (combo.keys.size() > 6) throw SequenceError("Maximum six non-modifier keys per keyboard report");
    return combo;
}

// validate_sequence 는 Python validate_sequence 와 같은 순서로 검사합니다(헤더 주석 참고).
// 검사 순서까지 같아야 여러 오류가 겹친 시퀀스에서 같은 첫 오류 문장이 나온다.
std::vector<CompiledStep> validate_sequence(const Json& sequence, int width, int height, bool require_wait) {
    if (!sequence.is_array() || sequence.empty())
        throw SequenceError("sequence must be a nonempty list of one-key dictionaries");
    if (sequence.size() > 10000) throw SequenceError("sequence exceeds 10000 steps");
    std::vector<CompiledStep> result;
    result.reserve(sequence.size());
    bool last_was_action = false;
    bool seen_goto = false;
    static const std::map<std::string, StepKind> kinds{
        {"goto", StepKind::Goto}, {"wait", StepKind::Wait}, {"click", StepKind::Click},
        {"keyboard", StepKind::Keyboard}, {"keyboard_string", StepKind::KeyboardString},
        {"keydown", StepKind::KeyDown}, {"keyup", StepKind::KeyUp}, {"mousedown", StepKind::MouseDown},
        {"mouseup", StepKind::MouseUp}, {"release", StepKind::Release}};
    for (std::size_t i = 0; i < sequence.size(); ++i) {
        const auto& raw = sequence[i];
        if (!raw.is_object() || raw.size() != 1) throw step_error(i, "exactly one command per dict is required");
        const auto& name = raw.begin().key();
        const auto& arg = raw.begin().value();
        const auto kind = kinds.find(name);
        if (kind == kinds.end()) throw step_error(i, "unknown command " + py_repr_utf8(name));
        CompiledStep step;
        step.kind = kind->second;
        step.name = name;
        // wait 는 1ms..1시간. wait 를 뺀 모든 명령(release 포함)은 "동작"으로 센다.
        if (step.kind == StepKind::Wait) {
            const auto ms = plain_int(arg);
            if (!ms || *ms < 1 || *ms > 3600000) throw step_error(i, "wait must be integer milliseconds 1..3600000");
            step.wait_ms = static_cast<int>(*ms);
            last_was_action = false;
        } else {
            if (require_wait && last_was_action) throw step_error(i, "explicit wait required between HID actions");
            last_was_action = true;
        }
        switch (step.kind) {
        case StepKind::Goto: {
            if (!arg.is_object() || arg.size() != 2 || !arg.contains("x") || !arg.contains("y"))
                throw step_error(i, "goto requires {\"x\":int,\"y\":int}");
            const auto x = plain_int(arg["x"]);
            const auto y = plain_int(arg["y"]);
            if (!x || !y || *x < 0 || *x >= width || *y < 0 || *y >= height)
                throw step_error(i, "goto out of screen bounds");
            step.x = static_cast<int>(*x);
            step.y = static_cast<int>(*y);
            seen_goto = true;
            break;
        }
        case StepKind::Click: case StepKind::MouseDown: case StepKind::MouseUp: {
            const auto bits = button_bits(arg);
            if (!bits) throw step_error(i, "button must be 1=right, 2=left, 3=middle");
            if (!seen_goto) throw step_error(i, "goto required before absolute mouse button input");
            step.button_bits = *bits;
            break;
        }
        case StepKind::Keyboard: case StepKind::KeyDown: case StepKind::KeyUp:
            if (!arg.is_string()) throw step_error(i, "key combination must be string");
            step.combo = parse_combo(arg.get<std::string>());
            break;
        case StepKind::KeyboardString: {
            // text·interval_ms 는 필수, layout 만 선택이고 그 밖의 키는 거절한다(오타가 조용히 무시되지 않게).
            bool shape = arg.is_object() && arg.contains("text") && arg.contains("interval_ms");
            if (shape) {
                for (const auto& item : arg.items())
                    if (item.key() != "text" && item.key() != "interval_ms" && item.key() != "layout") shape = false;
            }
            if (!shape) throw step_error(i, "keyboard_string needs text, interval_ms, optional layout");
            const auto& value = arg["text"];
            const auto& interval = arg["interval_ms"];
            std::u32string chars;
            if (value.is_string()) chars = decode(value.get_ref<const std::string&>());
            if (!value.is_string() || chars.empty() || chars.size() > 2000)
                throw step_error(i, "keyboard_string text must be 1..2000 chars");
            const auto ms = plain_int(interval);
            if (!ms || *ms < 1 || *ms > 3600000)
                throw step_error(i, "interval_ms must be positive integer milliseconds");
            std::string layout = "us";
            if (arg.contains("layout")) {
                const auto& given = arg["layout"];
                if (!given.is_string() || (given != "us" && given != "ko_2set"))
                    throw step_error(i, "layout must be us or ko_2set");
                layout = given.get<std::string>();
            }
            for (char32_t ch : chars) {
                auto& strokes = step.text.emplace_back();
                if (layout == "us") {
                    const auto [mods, usage] = encode_ascii_char(ch);
                    strokes.push_back(KeyCombo{mods, {usage}});
                } else {
                    for (const auto& [mods, usage] : ko_strokes(ch)) strokes.push_back(KeyCombo{mods, {usage}});
                }
            }
            step.interval_ms = static_cast<int>(*ms);
            step.layout = layout;
            break;
        }
        case StepKind::Release:
            if (!arg.is_null()) throw step_error(i, "release value must be null");
            break;
        case StepKind::Wait:
            break;
        }
        result.push_back(std::move(step));
    }
    return result;
}

// needs_mouse 는 goto·click·mousedown·mouseup 이 하나라도 있는지입니다(Python decision.run_sequence).
// 마우스 보고서 구독이 없을 때 제출 전에 거절하려고 쓴다.
bool needs_mouse(const std::vector<CompiledStep>& steps) {
    return std::any_of(steps.begin(), steps.end(), [](const CompiledStep& s) {
        return s.kind == StepKind::Goto || s.kind == StepKind::Click || s.kind == StepKind::MouseDown ||
               s.kind == StepKind::MouseUp;
    });
}

// needs_keyboard 는 keyboard·keyboard_string·keydown·keyup 이 하나라도 있는지입니다.
// 키보드 보고서 구독이 없을 때 제출 전에 거절하려고 쓴다. release 는 어느 쪽도 요구하지 않는다(Python 과 같다).
bool needs_keyboard(const std::vector<CompiledStep>& steps) {
    return std::any_of(steps.begin(), steps.end(), [](const CompiledStep& s) {
        return s.kind == StepKind::Keyboard || s.kind == StepKind::KeyboardString || s.kind == StepKind::KeyDown ||
               s.kind == StepKind::KeyUp;
    });
}

// absolute_axis 는 픽셀 × 32767 / (크기 − 1) 을 짝수 반올림(Python round)한 값입니다.
// Report Map 의 절대 좌표 논리 범위가 0..32767 이고 양 끝 픽셀이 범위 양 끝에 와야 Windows 가 같은 픽셀로 되돌린다.
std::uint16_t absolute_axis(int pixel, int size) {
    return static_cast<std::uint16_t>(std::nearbyint(pixel * 32767.0 / (size - 1)));
}

}  // namespace pi::common
