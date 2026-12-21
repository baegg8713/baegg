/*
 * [파일 개요] decode.cpp — 프로토콜 역분석 결과를 코드로 옮긴 해석기 본체(이 계층에서 가장 큰 파일)
 *
 * (앱으로서 설명) 구조(아래에서 위로 읽으면 쉽다):
 *   decode()                       ← 입구(파일 맨 끝). 포트·방향으로 아래 셋 중 하나로 보낸다.
 *     ├ decode_4011()              ← 보조 연결: 캐릭터 시작 이름, 말하기(채팅), 이동 격자
 *     ├ decode_c2s_8000()          ← 클라이언트 요청: XOR 마스크를 풀고 길이별로 전투 요청·복귀·화면 열기·공격 기록 판정
 *     └ decode_s2c_8000()          ← 서버 응답: opcode 별 거대한 if-else 사슬. 모르면 decode_message()(오프라인 해석기)로
 *   보조 함수: position_updates(0x03EE 좌표), decode_0407(맵 진입), experience_fields(경험치), uleb/read_varuint64_fields(가변 정수).
 *   앱 판단에 직접 쓰는 opcode 는 ARCHITECTURE §7.1 표에 정리되어 있다(0x03EE 위치, 0x03F0 전투 진입/거절 코드, 0x308C·0x32DF·0x0FA4 전투 종료,
 *   0x1772 포만감, 0x0619 전투모드, 0x061B 본캐 id, 0x0709/0x0407 맵 이동, 0x753A 캐릭터 선택 등).
 *
 * (개발지식을 위한 설명) 역분석 해석기의 방어적 설계:
 *   - "opcode + 정확한 본문 길이 + 고정 바이트" 세 가지가 모두 맞을 때만 그 kind 로 인정한다(오탐 방지).
 *   - 구조가 맞지 않으면 DecodeError 를 던져 decode_error 레코드로 남긴다(조용히 틀린 값을 쓰지 않음).
 *   - 바이트 위치·조건·오류 문구가 Python 판과 완전히 같아야 골든 테스트(tests/data/packet/decode_cases.jsonl)를 통과한다.
 */
#include "decode.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>

#include "common/game_types.hpp"
#include "cp949.hpp"

namespace pi::interpret::packet {

namespace {

// kIgnoredOpcodes 는 해석 결과를 내보내지 않고 버리는 S2C opcode 입니다(Python IGNORED_OPCODES).
// 0x1F82 는 채팅 후보, 0x2713 은 의미 미확인. 판단에 쓰지 않는 잦은 메시지라 기록량을 줄이려는 것으로 보인다.
bool is_ignored_opcode(std::uint32_t opcode) { return opcode == 0x2713 || opcode == 0x1F82; }

// screen_request 는 C2S 8바이트 요청의 opcode → 화면 이름입니다(Python SCREEN_REQUESTS).
// 사용자가 어떤 창을 열었는지 표시하려는 것이고, 같은 화면이 여러 opcode 를 가질 수 있다. 없으면 nullptr.
// (앱으로서 설명) 사용자가 게임에서 연 창(인벤토리·창고 등)을 로그·UI 에 표시하려는 표. 자동 입력 판단에는 쓰지 않는다.
const char* screen_request(std::uint64_t code) {
    static const std::map<std::uint64_t, const char*> table = {  // (언어/문법 설명) 함수 안 static const map: 첫 호출 때 한 번 만든다. 중괄호 목록 {{키, 값}, ...} 으로 초기화한다.
        {0x2FDE, "인벤토리"},       {0x2FDC, "공유물품 주막"}, {0x2FEF, "공유물품 주막"},
        {0x31AA, "정령 보관소"},    {0x3007, "옷장"},          {0x0B5B, "아이템 받기"},
        {0x326A, "상단 정보"},      {0x3257, "상단 정보"},     {0x32A2, "상단 토벌"},
        {0x32C1, "상단 연구"},      {0x32A9, "상단 상점"},     {0x327A, "상단 창고"},
        {0x3067, "거대 보스"},      {0x2FC6, "육의전"},        {0x3055, "육의전"},
        {0x32E4, "육의전 물품 등록"}, {0x30A0, "정령 포획 시도"}, {0x328B, "시간은 금"},
        {0x05E0, "보유 재산"},      {0x05E2, "보유 재산"},
    };
    auto it = table.find(code);
    return it == table.end() ? nullptr : it->second;
}

// screen_response 는 S2C (opcode, 본문 길이) → 화면 이름입니다(Python SCREEN_RESPONSES).
// 같은 opcode 라도 길이가 다르면 다른 메시지일 수 있어 길이까지 맞을 때만 화면 응답으로 본다. 없으면 nullptr.
const char* screen_response(std::uint32_t opcode, std::size_t length) {
    static const std::map<std::pair<std::uint32_t, std::size_t>, const char*> table = {  // (언어/문법 설명) pair 를 키로 쓰는 map. pair 는 operator< 가 있어 (opcode, length) 사전순으로 정렬된다.
        {{0x2FDF, 211}, "인벤토리"},   {{0x2FDD, 208}, "공유물품 주막"}, {{0x31AB, 16}, "정령 보관소"},
        {{0x3008, 804}, "옷장"},       {{0x326B, 1486}, "상단 정보"},    {{0x3258, 276}, "상단 정보"},
        {{0x32A3, 880}, "상단 토벌"},  {{0x32C2, 68}, "상단 연구"},      {{0x32AA, 1524}, "상단 상점"},
        {{0x3068, 8}, "거대 보스"},    {{0x2FC7, 36}, "육의전"},         {{0x3056, 36}, "육의전"},
        {{0x32E5, 4}, "육의전 물품 등록"}, {{0x30A1, 4}, "정령 포획 시도"}, {{0x05E1, 32}, "보유 재산"},
        {{0x05E3, 4}, "보유 재산"},
    };
    auto it = table.find({opcode, length});
    return it == table.end() ? nullptr : it->second;
}

// unmask 는 bytes 를 SHORT_CLIENT_MASK 로 반복 XOR 해 풉니다.
// cyclic=false 면 Python zip 처럼 마스크 길이(17)까지만 풀고, true 면 마스크를 반복한다.
// (개발지식을 위한 설명) XOR 마스크 풀기: out[i] = in[i] ^ key[i % 17]. 같은 연산을 두 번 하면 원본이 되는 XOR 의 성질을 이용한다.
ByteVec unmask(ByteView bytes, bool cyclic) {
    std::size_t n = cyclic ? bytes.size() : std::min(bytes.size(), SHORT_CLIENT_MASK.size());
    ByteVec out(n);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = bytes[i] ^ SHORT_CLIENT_MASK[i % SHORT_CLIENT_MASK.size()];
    }
    return out;
}

// obj 는 kind 와 complete 를 가진 결과 dict 를 만듭니다.
// 거의 모든 결과가 이 두 키로 시작하므로 반복을 줄입니다(키 순서는 JSON 비교에 영향이 없다).
// (언어/문법 설명) 기본 인자(= false): obj("x") 로 부르면 complete 가 false 다. complete=true 는 "모든 필드를 해석했다"는 뜻으로 status=decoded 가 된다.
Json obj(const char* kind, bool complete = false) {
    return Json{{"kind", kind}, {"complete", complete}};
}

// entity_record 는 엔티티 레코드 dict 하나를 만듭니다(body_offset, length, id, x, y, type, subtype).
// 0x03F8 압축 엔티티와 PacketEvidence 의 내장·이웃 엔티티가 같은 키를 쓴다.
Json entity_record(std::size_t offset, std::size_t length, ByteView body) {
    return Json{{"body_offset", offset},
                {"length", length},
                {"entity_id", le_at(body, offset, 4)},
                {"x_candidate", le_at(body, offset + 4, 2)},
                {"y_candidate", le_at(body, offset + 6, 2)},
                {"type_raw", body[offset + 8]},
                {"subtype_raw", body[offset + 9]}};
}

// decode_c2s_8000 은 C2S 8000 메시지의 분기입니다(마스크로 가린 클라이언트 요청).
// 결과가 정해지면 true 와 함께 out 을 채운다(out 이 비면 기록하지 않는 메시지). 모르는 형식이면 false.
/*
 * (앱으로서 설명) 클라이언트(노트북의 거상)가 서버로 보낸 요청을 해석한다. 앱에 중요한 것:
 *   - battle_start_request_candidate(24바이트, 마스크 푼 꼬리가 0): 전투 요청 → PacketEvidence 가 거절 판정 1단계로 기록.
 *   - battle_return_request_candidate(꼬리 FFFF): 전투 복귀 요청, battle_marker 로 같은 전투인지 확인.
 *   - battle_rejection_notice_candidate(0x30DE): 클라이언트가 띄운 '전투 불가' 알림 → 판단 계층이 20초 영상 기록.
 *   - client_battle_records_candidate(72+44k 바이트): 전투 중 공격 기록 → 처치 수 추정.
 * (개발지식을 위한 설명) C2S 메시지는 opcode 헤더가 따로 없어 "길이(8/12/16/24/72+44k)"와 마스크를 푼 앞 바이트로 종류를 가른다.
 * (언어/문법 설명) DecodeOutput& out 은 출력 인자. 반환 bool 은 "이 함수가 결론을 냈는가", out 은 결론 내용이다.
 */
bool decode_c2s_8000(ByteView raw, DecodeOutput& out) {
    const std::size_t n = raw.size();
    // 24바이트: raw[19:23] 을 마스크 16~19번째로 풀어 모두 0 이면 전투 시작 요청, 뒤 2바이트가 FFFF 면 복귀 요청.
    if (n == 24) {
        std::uint8_t suffix[4];
        for (std::size_t i = 16; i < 20; ++i) {
            suffix[i - 16] = raw[i + 3] ^ SHORT_CLIENT_MASK[i % SHORT_CLIENT_MASK.size()];
        }
        if (suffix[0] == 0 && suffix[1] == 0 && suffix[2] == 0 && suffix[3] == 0) {
            out.result = obj("battle_start_request_candidate");
            return true;
        }
        if (suffix[2] == 0xFF && suffix[3] == 0xFF && (suffix[0] || suffix[1])) {
            Json result = obj("battle_return_request_candidate");
            result["battle_marker"] = suffix[0] | suffix[1] << 8;
            out.result = std::move(result);
            return true;
        }
    }
    // 짧은 요청: raw[3:-1] 을 마스크로 푼다. 마지막 1바이트는 마스크 대상이 아니다(검사 바이트로 보인다).
    if (n == 8 || n == 12 || n == 16) {
        ByteVec view_bytes = unmask(sub(raw, 3, n - 1), false);
        ByteView view(view_bytes);
        if (n == 8 && equals(sub(view, 2), {0, 0})) {
            std::uint64_t code = le(sub(view, 0, 2));
            if (const char* screen = screen_request(code)) {  // (언어/문법 설명) if 안에서 포인터를 선언·검사: nullptr 이 아니면 참. screen 은 이 if 블록 안에서만 보인다.
                Json result = obj("screen_request_candidate");
                result["screen"] = screen;
                result["opcode_raw"] = code;
                out.result = std::move(result);
                return true;
            }
            if (code == 0x32CE) {
                out.result = obj("battle_return_followup_candidate");
                return true;
            }
        }
        if (n == 12 && equals(sub(view, 2, 4), {0, 0})) {
            std::uint64_t code = le(sub(view, 0, 2));
            std::uint64_t value = le(sub(view, 4));
            if (code == 0x0618 && (view[4] == 0 || view[4] == 1)) {
                Json result = obj("combat_mode_request_candidate");
                result["combat"] = view[4] != 0;
                out.result = std::move(result);
                return true;
            }
            if (code == 0x30B1 && value <= 1) {
                Json result = obj("satiety_shortcut_candidate");
                result["shortcut"] = value + 1;
                out.result = std::move(result);
                return true;
            }
            if (code == 0x2F27) {
                Json result = obj("dice_request_candidate");
                result["value_raw"] = value;
                out.result = std::move(result);
                return true;
            }
            if (code == 0x2776 && value == 0) {
                Json result = obj("battle_field_signal_candidate");
                result["code_raw"] = code;
                out.result = std::move(result);
                return true;
            }
            static const std::map<std::uint64_t, std::pair<const char*, const char*>> queries = {
                {0x3001, {"거상 상점", "항목"}},
                {0x321E, {"육의전 물품 목록", "페이지"}},
                {0x2FBB, {"NPC 상호작용", "객체 ID"}},
                {0x309E, {"정령 탐색", "탐색 코드"}},
                {0x328F, {"시간은 금 이동", "목록 번호"}},
            };
            auto query = queries.find(code);
            if (query != queries.end()) {
                if (code == 0x321E) {
                    value &= 0xFFFF;
                }
                Json result = obj("screen_query_candidate");
                result["screen"] = query->second.first;
                result["label"] = query->second.second;
                result["value_candidate"] = value;
                result["opcode_raw"] = code;
                out.result = std::move(result);
                return true;
            }
        }
        if (n == 12 && equals(sub(view, 0, 4), {0x42, 0x06, 0, 0}) && equals(sub(view, 6), {0, 0})) {
            Json result = obj("tooltip_request");
            result["entry_id"] = le(sub(view, 4, 6));
            out.result = std::move(result);
            return true;
        }
        // 0x30DE: 클라이언트가 보내는 전투 거부 알림. 값 두 개를 u32 LE 로 읽는다.
        if (n == 16 && equals(sub(raw, 0, 2), {0x10, 0}) && equals(sub(view, 0, 4), {0xDE, 0x30, 0, 0})) {
            Json result = obj("battle_rejection_notice_candidate");
            result["opcode_raw"] = 0x30DE;
            result["values_raw"] = Json::array({le_at(view, 4, 4), le_at(view, 8, 4)});
            out.result = std::move(result);
            return true;
        }
        // (앱으로서 설명) 이 형태는 기록하지 않는다(out.result.reset() → 결과 없음 → drain 이 continue).
        if (n == 16 && equals(sub(view, 0, 4), {0x14, 0x27, 0, 0}) &&
            (equals(sub(view, 8, 10), {1, 0}) || equals(sub(view, 8, 10), {2, 0}))) {
            out.result.reset();
            return true;
        }
        if (n == 16 && equals(sub(view, 0, 4), {0x0B, 0x31, 0, 0}) && equals(sub(view, 6, 10), {'R', 'F', 'T', 'C'})) {
            out.result = obj("skill_preset_request_candidate");
            return true;
        }
        if (n == 12 && equals(sub(view, 0, 4), {0xFC, 0x03, 0, 0})) {
            Json result = obj("entity_lookup_candidate");
            result["entity_id"] = le(sub(view, 4));
            out.result = std::move(result);
            return true;
        }
        if (n == 12 && equals(sub(view, 0, 4), {0x44, 0x06, 0, 0}) && equals(sub(view, 6), {0, 0})) {
            Json result = obj("field_info_request");
            result["entry_id"] = le(sub(view, 4, 6));
            out.result = std::move(result);
            return true;
        }
        if (n == 16 && equals(sub(view, 0, 4), {0x06, 0x04, 0, 0}) &&
            (equals(sub(view, 8), {0, 0, 0, 0}) || equals(sub(view, 8), {1, 0, 0, 0}))) {
            Json result = obj("map_transition_request");
            result["destination_code_raw"] = le(sub(view, 4, 8));
            result["mode_raw"] = view[8];
            out.result = std::move(result);
            return true;
        }
        if (n == 8 && (equals(view, {0x3B, 0x75, 0, 0}) || equals(view, {0x34, 0x75, 0, 0}))) {
            Json result = obj("login_short_request_candidate");
            result["opcode_raw"] = le(view);
            out.result = std::move(result);
            return true;
        }
    }
    // 20바이트 C2S 는 내용을 풀지 않고 이동 패킷 후보로만 표시한다.
    if (n == 20) {
        out.result = obj("client_movement_candidate");
        return true;
    }
    // 72 + 44k 바이트: view[16:20]==0 이면 view[20:24] tick 과 44바이트(u32 11개) 레코드 반복.
    // 레코드 type 0x2043 이고 words[0]==5 이면 공격 보고로 보고 words[4] 로 words[5:8] 을 XOR 해 정규화한다.
    // (개발지식을 위한 설명) 고정 머리 + 고정 크기 레코드 반복 구조는 "(전체 - 머리) % 레코드크기 == 0" 으로 먼저 걸러 낸다.
    if (n >= 72 && (n - 72) % 44 == 0) {
        ByteVec view_bytes = unmask(sub(raw, 3, n - 1), true);
        ByteView view(view_bytes);
        if (zeros(sub(view, 16, 20), 4)) {
            Json records = Json::array();
            for (std::size_t offset = 24; offset + 44 <= view.size(); offset += 44) {
                std::uint32_t words[11];  // (언어/문법 설명) C 스타일 고정 배열(스택). 크기가 11 로 정해져 있어 vector 보다 가볍다.
                Json words_json = Json::array();
                for (int i = 0; i < 11; ++i) {
                    words[i] = static_cast<std::uint32_t>(le_at(view, offset + 4 * i, 4));
                    words_json.push_back(words[i]);
                }
                Json record{{"type_raw", words[1]}, {"words_raw", std::move(words_json)}};
                if (words[1] == 0x2043 && words[0] == 5) {
                    record["attack_report_candidate"] = true;
                    record["normalized_words"] =
                        Json::array({words[4] ^ words[5], words[4] ^ words[6], words[4] ^ words[7]});
                }
                records.push_back(std::move(record));
            }
            Json result = obj("client_battle_records_candidate");
            result["tick_raw"] = le(sub(view, 20, 24));
            result["records"] = std::move(records);
            out.result = std::move(result);
            return true;
        }
    }
    return false;
}

// decode_4011 은 보조 연결(4011)의 분기입니다(캐릭터 시작, 말하기, 주기 신호, 이동 격자).
// 결과가 정해지면 true 와 out 을 채우고, 해당 없으면 false(이후 unknown 이 된다).
/*
 * (앱으로서 설명) 4011 포트는 말하기(채팅)·보조 기능 연결이다. aux_character_start_candidate 의 이름은 PlayerIdentity 가
 *   본캐 id 를 찾는 데 쓰고, 귓속말/말하기는 로그·진단용이다.
 * (개발지식을 위한 설명) 문자열 칸은 [길이 2B][cp949 바이트...][NUL] 형태라 길이와 마지막 0 을 함께 검사해 구조를 확인한다.
 */
bool decode_4011(ByteView raw, Direction direction, const GameLookup& lookup, DecodeOutput& out) {
    const std::size_t n = raw.size();
    // C2S: 캐릭터 시작(raw[2:4]=0x0001, raw[10:12]=뒤따르는 이름 길이, NUL 로 끝나는 cp949 이름).
    if (direction == Direction::C2S && n >= 14 && equals(sub(raw, 2, 4), {1, 0}) && raw[n - 1] == 0 &&
        le(sub(raw, 10, 12)) == n - 12) {
        Json result = obj("aux_character_start_candidate");
        result["name"] = strict_text(sub(raw, 12));
        out.result = std::move(result);
        return true;
    }
    // S2C: 0x0E 는 반복 말하기(본문 앞에 '0'), 0x0C 는 주변 말하기. raw[4:8] 보낸이 id, raw[8:10] 이름 길이.
    if (direction == Direction::S2C && n >= 15 &&
        (equals(sub(raw, 2, 4), {0x0E, 0}) || equals(sub(raw, 2, 4), {0x0C, 0}))) {
        bool repeating = raw[2] == 0x0E;
        std::uint64_t sender_id = le_at(raw, 4, 4);
        std::size_t name_length = static_cast<std::size_t>(le_at(raw, 8, 2));
        std::size_t end = 10 + name_length;
        // (언어/문법 설명) throw 는 예외를 던져 현재 함수를 즉시 빠져나간다. MonitorDecoder::drain 의 catch(DecodeError) 가 받는다.
        if (name_length < 2 || end + 4 > n || raw[end - 1] != 0) {
            throw DecodeError("반복 말하기 이름 길이 불일치");
        }
        std::uint64_t text_length = le(sub(raw, end, end + 2));
        ByteView text = sub(raw, end + 2);
        // Python 은 text 가 비면 text[0]/text[-1] 에서 IndexError 로 캡처가 멈춘다고 알려져 있었다.
        // 위 검사(end + 4 <= n)로 text 는 항상 2바이트 이상이라 실제로는 생기지 않지만, 길이 검사로 한 번 더 막는다.
        if (text_length != text.size() || text.empty() || (repeating && text[0] != 0x30) || text.back() != 0) {
            throw DecodeError("말하기 본문 형식 불일치");
        }
        Json result = obj(repeating ? "repeat_speech" : "local_speech");
        result["sender_id_raw"] = sender_id;
        result["sender"] = strict_text(sub(raw, 10, end));
        result["text"] = strict_text(sub(text, repeating ? 1 : 0));
        out.result = std::move(result);
        return true;
    }
    // C2S 의 4바이트 고정 메시지는 내용이 없는 주기 신호로 보여 기록하지 않는다.
    if (direction == Direction::C2S && equals(raw, {4, 0, 0, 0})) {
        out.result.reset();
        return true;
    }
    if (direction == Direction::C2S && equals(raw, {4, 0, 4, 0})) {
        Json result = obj("battle_field_signal_candidate");
        result["code_raw"] = 4;
        out.result = std::move(result);
        return true;
    }
    // C2S 10바이트: 이동 목표 격자(맵 index, 격자 x, y). 맵 이름표에 있는 맵일 때만 받아들인다.
    if (direction == Direction::C2S && n == 10 && equals(sub(raw, 0, 4), {0x0A, 0, 3, 0})) {
        std::uint64_t map_index = le_at(raw, 4, 2);
        const Json& map_info = lookup.map(map_index);
        if (py_truthy(map_info)) {
            Json result = obj("movement_grid_candidate");
            result["map_index"] = map_index;
            result["map_name"] = map_info.at("name");
            result["grid_x"] = le_at(raw, 6, 2);
            result["grid_y"] = le_at(raw, 8, 2);
            out.result = std::move(result);
            return true;
        }
    }
    return false;
}

// decode_0407 은 0x0407 맵 진입 스냅샷을 해석합니다.
// body[12:14] 엔티티 수, body[14:16] 끝 12바이트 꼬리 레코드 수. 본캐 레코드 위치를 찾아 좌표·맵을 읽는다(type 0x42·0x43 은 플레이어 계열).
// (앱으로서 설명) 0x0407 은 맵에 들어갈 때 오는 스냅샷. 내 캐릭터 레코드를 찾아 새 맵 이름과 내 좌표를 얻는다 → 상태 계층이 맵 변경으로 처리(map_transition_candidate).
Json decode_0407(ByteView body, std::optional<std::uint32_t> player_id, const GameLookup& lookup) {
    const std::int64_t n = static_cast<std::int64_t>(body.size());
    std::uint64_t entities = le_at(body, 12, 2);
    std::uint64_t tail_count = le_at(body, 14, 2);
    std::int64_t tail_start = n - 12 * static_cast<std::int64_t>(tail_count);
    if (tail_start < 20 + static_cast<std::int64_t>(entities) * 9) {
        throw DecodeError("0407 객체 수와 본문 길이 불일치");
    }
    Json result = obj("map_transition_candidate");
    result["entity_count_candidate"] = entities;
    result["tail_count_candidate"] = tail_count;
    // 엔티티가 하나면 첫 레코드(offset 20)가 본캐다. 여럿이면 본캐 id 하위 16비트가 한 번만 나오는 위치를 쓴다.
    std::optional<std::int64_t> offset;
    if (entities == 1) {
        offset = 20;
    }
    if (entities >= 2 && player_id) {
        std::uint8_t lo = static_cast<std::uint8_t>(*player_id & 0xFF);
        std::uint8_t hi = static_cast<std::uint8_t>((*player_id >> 8) & 0xFF);
        std::vector<std::int64_t> matches;
        for (std::int64_t pos = 20; pos < tail_start - 54; ++pos) {
            if (body[pos] == lo && body[pos + 1] == hi && (body[pos + 8] == 0x42 || body[pos + 8] == 0x43)) {
                matches.push_back(pos);
            }
        }
        if (matches.size() == 1) {
            offset = matches[0];
        }
    } else if (entities >= 2 && equals(sub(body, 28, 30), {0x4D, 0x46})) {
        // 맵 스냅샷에서 두 번째 객체 앞에 짧은 레코드가 관찰된 경우다.
        offset = 42;
    }
    if (offset && *offset + 9 <= tail_start && (body[*offset + 8] == 0x42 || body[*offset + 8] == 0x43)) {
        std::size_t at = static_cast<std::size_t>(*offset);
        std::uint64_t ident = le_at(body, at, 4);
        std::uint64_t x = le_at(body, at + 4, 2);
        std::uint64_t y = le_at(body, at + 6, 2);
        result["entry_entity_id"] = ident;
        result["x_candidate"] = x;
        result["y_candidate"] = y;
        if (player_id && *player_id == (ident & 0xFFFF)) {
            std::uint64_t map_index = ident >> 16;
            const Json& map_info = lookup.map(map_index);
            if (py_truthy(map_info)) {
                result["map_index_candidate"] = map_index;
                result["map_name_candidate"] = map_info.at("name");
            }
        }
        Json portals = lookup.related_portals(static_cast<std::int64_t>(x), static_cast<std::int64_t>(y));
        if (!portals.empty()) {
            result["related_portals"] = std::move(portals);
        }
    }
    return result;
}

// decode_s2c_8000 은 S2C 8000 메시지의 opcode 분기입니다(raw[3:7] opcode, raw[7:] 본문).
// 무시 opcode 면 result 가 빈 DecodeOutput 을, 그 밖은 결과 dict 를 돌려준다. 모르는 opcode 는 decode_message 로 넘긴다.
/*
 * (앱으로서 설명) 서버→클라이언트 본 연결 메시지 해석. 긴 if-else 사슬의 각 가지가 opcode 하나(또는 같은 opcode 의 길이별 변형)다.
 *   자동 사냥·전투에 핵심인 가지(주석으로 표시): 0x03EE 위치, 0x0619 전투모드, 0x061B 본캐 id, 0x03F9/0x03FA 엔티티,
 *   0x3239·0x03F0(4B) 거절 판정 재료, 0x03F0(긴 본문) 전투 진입, 0x308C·0x32DF·0x0FA4 전투 종료, 0x1772 포만감,
 *   0x0709·0x0407 맵 이동, 0x753A 캐릭터 선택. 나머지는 진단·표시용(화면 응답, 주사위, 장비 등).
 * (개발지식을 위한 설명) 헤더 = [길이 2B][0x00][opcode 4B LE], 본문 = raw[7:]. n 은 본문 길이다.
 */
DecodeOutput decode_s2c_8000(ByteView raw, std::optional<std::uint32_t> player_id, const GameLookup& lookup) {
    const std::uint32_t opcode = static_cast<std::uint32_t>(le(sub(raw, 3, 7)));
    const ByteView body = sub(raw, 7);
    const std::size_t n = body.size();
    DecodeOutput out;
    out.opcode = opcode;
    // (앱으로서 설명) 너무 잦고 판단에 쓰지 않는 opcode(채팅 0x1F82 등)는 result 없이 돌려줘 기록하지 않는다.
    if (is_ignored_opcode(opcode)) {
        return out;
    }
    Json result;
    if (opcode == 0x03EE) {
        // (앱으로서 설명) [핵심] 0x03EE 엔티티 위치 갱신 묶음 → GameState::position 이 몬스터·캐릭터 좌표를 갱신한다(Hunter 가 가장 가까운 몬스터를 고르는 근거).
        result = position_updates(body);
    } else if (opcode == 0x2F28 && n == 4 && equals(sub(body, 0, 2), {0, 0})) {
        result = obj("dice_result_candidate");
        result["value"] = le(sub(body, 2));
    } else if (opcode == 0x1BAE && n == 28 && equals(sub(body, 0, 4), {1, 0, 0, 0})) {
        std::uint64_t armor = le_at(body, 4, 4);
        std::uint64_t code = le_at(body, 8, 4);
        std::uint64_t amount = le_at(body, 12, 8);
        std::uint64_t reward = le_at(body, 20, 4);
        std::uint64_t quantity = le_at(body, 24, 4);
        result = obj("experience_exchange_candidate");
        result["experience_amount"] = amount;
        result["armor_id"] = armor;
        result["armor_name"] = lookup.item_name(armor);
        result["code_raw"] = code;
        result["reward_raw"] = reward;
        result["reward_name_candidate"] = lookup.item_name(reward & 0xFFFF);
        result["quantity_candidate"] = quantity;
    } else if (opcode == 0x0619 && n == 4 && (equals(sub(body, 2), {0, 0}) || equals(sub(body, 2), {1, 0}))) {
        // (앱으로서 설명) [핵심] 0x0619 전투모드 상태. 꺼져 있으면 Phase=FieldBlocked, 확인 전이면 FieldUnconfirmed.
        result = obj("combat_mode", true);
        result["entity_id"] = le_at(body, 0, 2);
        result["combat"] = le_at(body, 2, 2) != 0;
    } else if ((opcode == 0x0622 || opcode == 0x0623) && n == 4) {
        result = obj(opcode == 0x0622 ? "battle_wait_signal_candidate" : "entity_status_signal_candidate");
        result["entity_id"] = le_at(body, 0, 2);
        result["detail_raw"] = le_at(body, 2, 2);
    } else if (opcode == 0x328C && n >= 4 && body[0] == 0 && equals(sub(body, 2, 4), {0, 0})) {
        // 0x328C: "시간은 금" 목적지 목록. body[1] 이 개수이고 16바이트(slot, map, extra, x, y) 레코드가 이어진다.
        std::size_t count = body[1];
        if (4 + count * 16 != n) {
            throw DecodeError("시간은 금 목적지 목록 길이 불일치");
        }
        Json destinations = Json::array();
        for (std::size_t offset = 4; offset < n; offset += 16) {
            std::uint64_t index = le_at(body, offset + 2, 2);
            destinations.push_back(Json{{"slot", le_at(body, offset, 2)},
                                        {"map_index", index},
                                        {"map_name", lookup.map_name(index)},
                                        {"x_candidate", le_at(body, offset + 8, 4)},
                                        {"y_candidate", le_at(body, offset + 12, 4)},
                                        {"extra_raw", le_at(body, offset + 4, 4)}});
        }
        result = obj("timed_destinations_candidate");
        result["destinations"] = std::move(destinations);
    } else if (opcode == 0x0709 && n >= 20 && zeros(sub(body, 0, 4), 4)) {
        // (앱으로서 설명) [핵심] 0x0709 맵 이동(map_transition_candidate). 상태 계층이 엔티티 표를 비우고 새 맵으로 바꾼다.
        // 0x0709: 시간은 금 이동 결과. 맵 이름표에 있는 맵이면 맵 전환으로 본다.
        std::uint64_t index = le_at(body, 4, 2);
        const Json& map_info = lookup.map(index);
        result = obj("unknown");
        if (py_truthy(map_info)) {
            result["kind"] = "map_transition_candidate";
            result["map_index_candidate"] = index;
            result["map_name_candidate"] = map_info.at("name");
            result["x_candidate"] = le_at(body, 6, 2);
            result["y_candidate"] = le_at(body, 8, 2);
            result["transition_source"] = "timed_destination";
        }
    } else if (opcode == 0x0643 && n >= 16 && body[15] == 0) {
        result = obj("tooltip_response");
        result["entry_id"] = le(sub(body, 0, 2));
        result["title"] = strict_text(sub(body, 2, 13));
        result["text"] = strict_text(sub(body, 16));
        result["tag_raw"] = le(sub(body, 13, 15));
    } else if (opcode == 0x30FA && n == 20) {
        std::uint64_t prefix = le_at(body, 0, 4), actor = le_at(body, 4, 4), a = le_at(body, 8, 4),
                      b = le_at(body, 12, 4), state = le_at(body, 16, 4);
        if (prefix == 0 && a == 15 && b == 15 && state <= 1) {
            result = obj("mount_state_candidate");
            result["entity_id"] = actor;
            result["mounted"] = state != 0;
        } else {
            result = obj("unknown");
        }
    } else if (opcode == 0x03FE && n == 12) {
        std::uint64_t item_id = le_at(body, 4, 4);
        result = obj("field_item_drop_candidate");
        result["x"] = le_at(body, 0, 2);
        result["y"] = le_at(body, 2, 2);
        result["item_id_raw"] = item_id;
        result["quantity_candidate"] = le_at(body, 8, 4);
        Json name = lookup.item_name(item_id);
        if (py_truthy(name)) {
            result["item_name_candidate"] = std::move(name);
        }
    } else if (opcode == 0x044D && n == 28) {
        // (앱으로서 설명) 0x044D 전투 로스터(참가 슬롯 유형). PacketEvidence 가 기억했다가 전투 진입 스냅샷과 같은지 비교한다.
        Json types = Json::array();
        int occupied = 0;
        for (std::size_t i = 0; i < 12; ++i) {
            std::uint64_t code = le_at(body, 2 + 2 * i, 2);
            types.push_back(code);
            occupied += code != 0;
        }
        result = obj("battle_roster_candidate");
        result["entity_id"] = le_at(body, 0, 2);
        result["types_raw"] = std::move(types);
        result["occupied_slots_candidate"] = occupied;
        result["tail_raw"] = le_at(body, 26, 2);
    } else if (opcode == 0x044E && n >= 12 && n % 4 == 0) {
        std::uint64_t count = le_at(body, 0, 4);
        std::vector<std::uint64_t> values;
        for (std::size_t offset = 4; offset < n; offset += 4) {
            values.push_back(le_at(body, offset, 4));
        }
        bool rest_zero = true;
        if (count > 0 && count < values.size()) {
            for (std::size_t i = count; i + 1 < values.size(); ++i) {
                rest_zero = rest_zero && values[i] == 0;
            }
        }
        if (count > 0 && count < values.size() && rest_zero) {
            result = obj("battle_participants_candidate");
            result["types_raw"] = Json(std::vector<std::uint64_t>(values.begin(), values.begin() + count));
            result["tail_raw"] = values.back();
        } else {
            result = obj("unknown");
        }
    } else if (opcode == 0x306B && n == 28 && contains_byte(sub(body, 0, 20), 0)) {
        result = obj("global_notice_candidate");
        result["label"] = strict_text(sub(body, 0, 20));
    } else if (const char* screen = screen_response(opcode, n)) {
        result = obj("screen_response_candidate");
        result["screen"] = screen;
    } else if (opcode == 0x3002 && (n == 44 || n == 1580)) {
        result = obj("screen_response_candidate");
        result["screen"] = "거상 상점";
    } else if (opcode == 0x309F && n == 16) {
        result = obj("screen_response_candidate");
        result["screen"] = "정령 탐색";
    } else if (opcode == 0x2F1C && n == 12 && equals(sub(body, 0, 4), {0xFF, 0xFF, 0xFF, 0xFF})) {
        result = obj("bank_view_candidate");
        result["account_balance"] = le(sub(body, 4));
    } else if ((opcode == 0x0B5C || opcode == 0x2FBC) && n >= 4 && n % 8 == 4) {
        std::uint64_t count = le(sub(body, 0, 4));
        if (count != (n - 4) / 8) {
            throw DecodeError("목록 개수와 본문 길이 불일치");
        }
        Json entries = Json::array();
        for (std::size_t offset = 4; offset < n; offset += 8) {
            std::uint64_t first = le_at(body, offset, 4);
            std::uint64_t second = le_at(body, offset + 4, 4);
            if (opcode == 0x0B5C) {
                entries.push_back(Json{{"item_id_raw", first},
                                       {"item_name_candidate", lookup.item_name(first)},
                                       {"quantity", second}});
            } else {
                entries.push_back(Json{{"entry_id", first}, {"value_raw", second}});
            }
        }
        if (opcode == 0x0B5C) {
            result = obj("claimable_items_candidate");
            result["items"] = std::move(entries);
        } else {
            result = obj("npc_options_candidate");
            result["entries"] = std::move(entries);
        }
    } else if (opcode == 0x327B && n >= 8 && (n - 8) % 12 == 0) {
        std::uint64_t count = le(sub(body, 6, 8));
        if (count != (n - 8) / 12) {
            throw DecodeError("상단 창고 개수와 본문 길이 불일치");
        }
        Json items = Json::array();
        for (std::size_t offset = 8; offset < n; offset += 12) {
            std::uint64_t item = le_at(body, offset, 4);
            items.push_back(Json{{"item_id_raw", item},
                                 {"item_name_candidate", lookup.item_name(item)},
                                 {"quantity_candidate", le_at(body, offset + 4, 4)},
                                 {"extra_raw", le_at(body, offset + 8, 4)}});
        }
        result = obj("guild_storage_candidate");
        result["items"] = std::move(items);
    } else if (opcode == 0x321F && n >= 4 && (n - 4) % 48 == 0) {
        std::uint64_t count = le(sub(body, 2, 4));
        if (count != (n - 4) / 48) {
            throw DecodeError("육의전 매물 개수와 본문 길이 불일치");
        }
        Json items = Json::array();
        for (std::size_t offset = 4; offset < n; offset += 48) {
            std::uint64_t item = le_at(body, offset + 4, 4);
            items.push_back(Json{{"listing_raw", le_at(body, offset, 4)},
                                 {"item_id_raw", item},
                                 {"item_name_candidate", lookup.item_name(item)},
                                 {"quantity_candidate", le_at(body, offset + 8, 4)}});
        }
        result = obj("market_list_candidate");
        result["items"] = std::move(items);
    } else if (opcode == 0x1F85 && n == 1204 && zeros(sub(body, 0, 4), 4)) {
        Json slots = Json::array();
        for (std::size_t i = 0; 4 + 12 * (i + 1) <= n; ++i) {
            std::size_t offset = 4 + 12 * i;
            std::uint64_t item_id = le_at(body, offset, 4);
            if (item_id) {
                slots.push_back(Json{{"slot", i},
                                     {"item_id_raw", item_id},
                                     {"quantity_candidate", le_at(body, offset + 4, 4)},
                                     {"extra_raw", le_at(body, offset + 8, 4)}});
            }
        }
        result = obj("shared_stash_candidate");
        result["slots"] = std::move(slots);
    } else if (opcode == 0x3281 && n == 12 && equals(sub(body, 4, 8), {1, 0, 0, 0})) {
        result = obj("attendance_hint_candidate");
        result["event_raw"] = le_at(body, 0, 4);
        result["value_raw"] = le_at(body, 8, 4);
    } else if (opcode == 0x0407 && n >= 20 && zeros(sub(body, 0, 4), 4) && zeros(sub(body, 8, 12), 4)) {
        // (앱으로서 설명) [핵심] 0x0407 맵 진입 스냅샷 → decode_0407.
        result = decode_0407(body, player_id, lookup);
    } else if ((opcode == 0x0A29 || opcode == 0x0A2B) && n == 20 && zeros(sub(body, 0, 4), 4)) {
        result = obj("bank_balance");
        result["transaction"] = opcode == 0x0A29 ? "deposit" : "withdrawal";
        result["account_balance"] = le_at(body, 4, 8);
        result["carried_cash"] = le_at(body, 12, 8);
    } else if (opcode == 0x0645 && n == 60 && zeros(sub(body, 0, 4), 4)) {
        std::string label = c949(sub(body, 28, 40));
        result = obj("field_info_response");
        result["entry_id"] = le(sub(body, 4, 6));
        result["category_raw"] = body[6];
        // 대체 문자(U+FFFD, UTF-8 EF BF BD)가 섞였으면 깨진 라벨로 보고 남기지 않는다.
        if (!label.empty() && label.find("\xEF\xBF\xBD") == std::string::npos) {
            result["label_candidate"] = label;
        }
    } else if (opcode == 0x07D9 && n == 20 && zeros(sub(body, 0, 4), 4)) {
        result = obj("shop_wallet_candidate");
        result["carried_cash"] = le_at(body, 4, 8);
        result["other_raw"] = le_at(body, 12, 8);
    } else if (opcode == 0x07DC && n == 20 && zeros(sub(body, 16), 4)) {
        result = obj("shop_sale_candidate");
        result["amount_candidate"] = le_at(body, 12, 4);
        result["slot_raw"] = le_at(body, 4, 4);
        result["first_raw"] = le_at(body, 0, 4);
        result["token_raw"] = le_at(body, 8, 4);
    } else if (opcode == 0x03F8 && n >= 8) {
        // (앱으로서 설명) 0x03F8 엔티티 컨테이너(여러 엔티티를 22바이트 압축 레코드로 묶어 보냄).
        // 0x03F8: 엔티티 컨테이너. 헤더 u16 4개(엔티티 수, id 수, 꼬리 수, 헤더) + id 목록 + 엔티티 구간 + 12바이트 꼬리.
        // 엔티티 구간이 정확히 22바이트 × 수이고 모두 몬스터 type 이면 압축 엔티티 레코드로 읽는다.
        std::uint64_t entities = le_at(body, 0, 2);
        std::uint64_t id_count = le_at(body, 2, 2);
        std::uint64_t tail_count = le_at(body, 4, 2);
        std::uint64_t header = le_at(body, 6, 2);
        std::int64_t end = 8 + 2 * static_cast<std::int64_t>(id_count);
        std::int64_t tail_start = static_cast<std::int64_t>(n) - 12 * static_cast<std::int64_t>(tail_count);
        if (end > tail_start || (entities == 0 && end != tail_start)) {
            throw DecodeError("03F8 개수와 본문 길이 불일치");
        }
        Json ids = Json::array();
        for (std::int64_t offset = 8; offset + 2 <= end; offset += 2) {
            ids.push_back(le_at(body, static_cast<std::size_t>(offset), 2));
        }
        result = obj("entity_container_candidate");
        result["entity_count_candidate"] = entities;
        result["ids_raw"] = std::move(ids);
        result["tail_count_candidate"] = tail_count;
        result["header_raw"] = header;
        // 엔티티 구간이 정확히 22바이트 × 수이면 압축 엔티티 레코드로 읽고, type 이 몬스터·유저인 레코드만 넣는다.
        // 예전에는 하나라도 몬스터가 아니면 전부 버려, 유저·NPC 가 섞인 컨테이너의 몬스터가 모두 유형 미분류로 남았다.
        if (entities && tail_start - end == static_cast<std::int64_t>(entities) * 22) {
            Json compact = Json::array();
            for (std::int64_t offset = end; offset < tail_start; offset += 22) {
                const std::uint8_t type = body[static_cast<std::size_t>(offset) + 8];
                if (is_monster_type(type) || type == 0x42 || type == 0x43)
                    compact.push_back(entity_record(static_cast<std::size_t>(offset), 22, body));
            }
            if (!compact.empty()) result["compact_entities"] = std::move(compact);
        }
    } else if (opcode == 0x7535 && n == 700 && equals(sub(body, 0, 4), {0xB0, 0, 0, 0})) {
        result = obj("secondary_login_screen_candidate");
    } else if (opcode == 0x0034 && equals(body, {1, 0, 0, 0, 1, 0, 0, 0})) {
        result = obj("secondary_login_transition_candidate");
    } else if (opcode == 0x753A && n == 276 && equals(sub(body, 0, 4), {3, 1, 0, 0})) {
        // (앱으로서 설명) [핵심] 0x753A 캐릭터 선택 화면 → 본캐 id·전투 기억을 모두 버린다(캐릭터가 바뀔 수 있으므로).
        result = obj("character_selection_candidate");
    } else if (opcode == 0x3201 && n == 16 && equals(sub(body, 0, 4), {2, 0, 0, 0})) {
        result = obj("game_entry_candidate");
    } else if (opcode == 0x3201 && zeros(body, 4)) {
        result = obj("game_entry_candidate");
        result["variant"] = "short";
    } else if (opcode == 0x2F3C && n == 52 && zeros(sub(body, 0, 4), 4) && !any_nonzero(sub(body, 16))) {
        result = obj("entry_data_candidate");
        result["key_raw"] = le_at(body, 4, 4);
        result["extra_raw"] = le_at(body, 8, 4);
        result["value_raw"] = le_at(body, 12, 4);
    } else if (opcode == 0x2711 && n == 20 && le_at(body, 0, 4) == 1665 &&
               (le_at(body, 4, 4) == 11 || le_at(body, 4, 4) == 12)) {
        result = obj("server_periodic_candidate");
        result["group_raw"] = le_at(body, 8, 4);
        result["counter_candidate"] = le_at(body, 12, 4);
    } else if (opcode == 0x2715 && n == 40 && contains_byte(sub(body, 4, 26), 0)) {
        result = obj("announcement_candidate");
        result["label"] = strict_text(sub(body, 4, 26));
        result["code_raw"] = le(sub(body, 0, 4));
    } else if (opcode == 0x1E7C && n == 88 && contains_byte(sub(body, 0, 42), 0)) {
        std::string label = strict_text(sub(body, 0, 42));
        ByteView time_raw = sub(body, 42, 61);
        // 정규식 \d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2} (bytes 패턴이라 ASCII 숫자만).
        static const char* pattern = "dddd-dd-dd dd:dd:dd";
        bool stamp = time_raw.size() == 19;
        for (std::size_t i = 0; stamp && i < 19; ++i) {
            stamp = pattern[i] == 'd' ? (time_raw[i] >= '0' && time_raw[i] <= '9')
                                      : time_raw[i] == static_cast<std::uint8_t>(pattern[i]);
        }
        if (!label.empty() && stamp) {
            result = obj("timestamped_notice_candidate");
            result["label"] = label;
            result["timestamp_raw"] = std::string(time_raw.begin(), time_raw.end());
        } else if (!label.empty() && !any_nonzero(sub(body, 42, 64))) {
            result = obj("label_notice_candidate");
            result["label"] = label;
        } else {
            result = obj("unknown");
        }
    } else if (opcode == 0x061B && n == 8 && equals(sub(body, 2), {0xFF, 0xFF, 2, 0, 0, 0})) {
        // (앱으로서 설명) [핵심] 0x061B 본캐 id. 이후 스트림의 player_id 가 되어 "어느 엔티티가 나인가"를 정한다.
        result = obj("player_id_candidate");
        result["entity_id"] = le(sub(body, 0, 2));
    } else if (opcode == 0x03F9 && n >= 9) {
        // (앱으로서 설명) [핵심] 0x03F9 엔티티 상세(id, 좌표, 유형 type_raw). 유형으로 몬스터/플레이어를 구분한다(is_monster_type). PacketEvidence 가 본문을 표본으로 저장한다.
        std::uint8_t kind = body[8];
        result = obj("entity_detail_candidate");
        result["entity_id"] = le_at(body, 0, 4);
        result["x_candidate"] = le_at(body, 4, 2);
        result["y_candidate"] = le_at(body, 6, 2);
        result["type_raw"] = kind;
        if (n >= 10) {
            result["subtype_raw"] = body[9];
        }
        if ((kind == 0x42 || kind == 0x43) && n >= 55) {
            Json slots = Json::array();
            for (std::size_t offset = 10; offset + 5 <= 55; offset += 5) {
                slots.push_back(Json{{"value_raw", le_at(body, offset, 4)}, {"suffix_raw", body[offset + 4]}});
            }
            result["slots_candidate"] = std::move(slots);
        }
    } else if (opcode == 0x03FA && n == 4) {
        // (앱으로서 설명) [핵심] 0x03FA 엔티티 갱신 신호. 상태 계층이 그 엔티티의 기억(유형·교전 신호)을 무효화한다.
        result = obj("entity_update_candidate");
        result["entity_id"] = le_at(body, 0, 2);
        result["value_raw"] = le_at(body, 2, 2);
    } else if (opcode == 0x2787 && n == 8) {
        result = obj("battle_sequence_candidate");
        result["value_raw"] = le_at(body, 0, 4);
        result["sequence_candidate"] = le_at(body, 4, 4);
    } else if (opcode == 0x2777 && n == 82 && le_at(body, 0, 4) == 1 && le_at(body, 4, 4) == 1 &&
               le_at(body, 8, 4) == 62 && le_at(body, 12, 4) == 0) {
        // 0x2777: 전투 기록. body[50:58] 의 아이템 id·수량이 그럴듯한 범위면 전리품으로 본다.
        std::uint64_t item_id = le_at(body, 50, 4);
        std::uint64_t quantity = le_at(body, 54, 4);
        result = obj("battle_record_candidate");
        if (item_id > 0 && item_id < 60000 && quantity > 0 && quantity < 10000) {
            result["kind"] = "battle_loot_candidate";
            result["item_id_raw"] = item_id;
            result["quantity_candidate"] = quantity;
            Json name = lookup.item_name(item_id);
            if (py_truthy(name)) {
                result["item_name_candidate"] = std::move(name);
            }
        }
    } else if (opcode == 0x3239 && n == 12) {
        // (앱으로서 설명) [핵심] 전투 거절 판정 2단계 재료.
        // 0x3239: 필드 이벤트. 전투 요청 직후에 오면 PacketEvidence 가 전투 거절 판단에 쓴다.
        result = obj("field_event_packet_candidate");
        result["values_raw"] = Json::array({le_at(body, 0, 4), le_at(body, 4, 4), le_at(body, 8, 4)});
    } else if (opcode == 0x03F0 && n == 4) {
        // (앱으로서 설명) [핵심] 전투 거절 판정 3단계 재료(코드 14). PacketEvidence 가 조건이 맞으면 kind 를 battle_rejection_response 로 바꾼다.
        // 0x03F0 4바이트: 짧은 전투 응답 코드(14 는 전투 거절 후보).
        result = obj("short_battle_response");
        result["code_raw"] = le(body);
    } else if (opcode == 0x03F0 && equals(sub(body, 0, 4), {2, 0, 0, 0}) &&
               (n >= 6065 || (n >= 5554 && equals(sub(body, 6, 12), {2, 0, 0, 0, 0, 0})))) {
        // (앱으로서 설명) [핵심] 전투 진입. 상태 계층이 Phase=Battle 로 바꾸고 battle_number 를 올리며, 판단 계층이 영상 판독(전투 배치)을 시작한다.
        // 0x03F0 긴 본문: 전투 진입 스냅샷. body[4:6] 전투 표식, body[62:86] 슬롯 12개 type(u16),
        // body[86:98] 은 차 있는 슬롯의 index 목록과 같아야 슬롯 정보로 인정한다.
        result = obj("battle_entry_candidate");
        result["snapshot_bytes"] = n;
        result["battle_marker"] = le(sub(body, 4, 6));
        Json types = Json::array();
        int occupied = 0;
        bool indices_match = true;
        for (std::size_t i = 0; i < 12; ++i) {
            std::uint64_t code = le_at(body, 62 + 2 * i, 2);
            types.push_back(code);
            occupied += code != 0;  // (언어/문법 설명) bool 이 int 로 바뀌어 더해진다(true=1). "0 이 아닌 슬롯 수" 세기.
            indices_match = indices_match && body[86 + i] == (code ? i : 0);
        }
        if (occupied && indices_match) {
            result["types_raw"] = std::move(types);
            result["occupied_slots_candidate"] = occupied;
        }
    } else if (opcode == 0x308C && n == 0) {
        // (앱으로서 설명) [핵심] 전투 종료 신호들(0x308C, 0x32DF, 0x0FA4). 상태 계층의 finish_battle 이 엔티티를 비우고 전투 전 좌표를 복원한다.
        result = obj("battle_end_candidate");
    } else if (opcode == 0x32DF && equals(body, {0, 0, 0, 0, 25, 0, 0, 0, 0, 0, 0, 0})) {
        result = obj("battle_end_notice_candidate");
        result["code_raw"] = 25;
    } else if (opcode == 0x1772 && (n == 8 || n == 104)) {
        // (앱으로서 설명) [핵심] 포만감. Hunter 가 낮으면 포만감.json 시퀀스(음식 먹기)를 확률적으로 실행하고, 0 이면 전투 불가로 본다.
        // 0x1772 8바이트에서 첫 값 2000 이면 둘째 값이 포만감(최대 4000)으로 보인다.
        std::uint64_t first = le_at(body, 0, 4);
        std::uint64_t second = le_at(body, 4, 4);
        if (n == 8 && first == 2000 && second <= 4000) {
            result = obj("satiety_candidate");
            result["current"] = second;
        } else {
            result = obj("battle_result_pair_candidate");
            result["first_raw"] = first;
            result["second_raw"] = second;
            result["body_length"] = n;
        }
    } else if (opcode == 0x0FA4 && equals(sub(body, 0, 1), {1}) &&
               ((n >= 611 && body[1] == 12) || (n >= 365 && (body[1] == 7 || body[1] == 8 || body[1] == 10)))) {
        // 0x0FA4: 전투 결과 스냅샷. body[1] 이 로스터 슬롯 수(7·8·10·12)이고 슬롯 수에 따라 최소 길이가 다르다.
        result = obj("battle_result_snapshot_candidate");
        result["snapshot_bytes"] = n;
        result["roster_slots_candidate"] = body[1];
    } else if ((opcode == 0x0611 || opcode == 0x0613) && zeros(body, 4)) {
        result = obj("equipment_response_candidate");
        result["action"] = opcode == 0x0611 ? "착용" : "해제";
    } else if (opcode == 0x05FE && zeros(body, 4)) {
        result = obj("equipment_response_candidate");
        result["action"] = "교체";
    } else if (opcode == 0x310D && n == 4) {
        result = obj("preset_status_candidate");
        result["value_raw"] = le(body);
    } else {
        // 여기서 모르는 opcode 는 오프라인 해석기에 맡긴다. 0x03FD 이름은 엄격 디코딩(strict_text)으로 다시 읽는다.
        // (개발지식을 위한 설명) 폴백(fallback): 실시간 해석기가 모르는 opcode 는 더 일반적인 오프라인 해석기로 넘겨 최소 구조라도 기록한다.
        result = decode_message(raw, Direction::S2C, 8000).result;
        if (result["kind"] == "entity_id_candidate") {
            result["complete"] = false;
        }
        if (result["kind"] == "entity_name_or_metadata") {
            result["name_cp949"] = strict_text(sub(body, 8, 29));
            result["affiliation_cp949_candidate"] = strict_text(sub(body, 29, 44));
        }
    }
    // 모든 S2C 결과에 경험치 필드 추출을 시도한다(해당 kind 가 아니면 아무것도 하지 않는다).
    experience_fields(body, result);
    out.result = std::move(result);
    return out;
}

}  // namespace

// (앱으로서 설명) 몬스터로 보는 type 바이트 값들. Hunter 의 사냥 대상 후보와 압축 엔티티 레코드 판정에 쓰인다.
bool is_monster_type(std::uint64_t code) {
    return code <= 0xFF && common::is_monster_type(static_cast<int>(code));
}

// (개발지식을 위한 설명) 실수를 "%.1f" 문자열로 만들었다가 다시 숫자로 읽는 것은 Python round(x, 1) 과 같은 결과를 얻는 실용적 기법이다(정확한 2진 값 기준 반올림).
double py_round1(double x) {
    // glibc printf 는 정확한 2진 값을 기준으로(동점은 짝수 쪽) 반올림하므로 Python round(x, 1) 의 문자열 경로와 같다.
    char text[64];
    std::snprintf(text, sizeof(text), "%.1f", x);
    return std::strtod(text, nullptr);
}

/*
 * (개발지식을 위한 설명) ULEB128 디코딩: 바이트마다 하위 7비트를 값에 (7*k)비트 밀어 붙이고, 최상위 비트가 0 이면 끝.
 *   예) 0xE5 0x8E 0x26 → 0x65 | 0x0E<<7 | 0x26<<14 = 624485. 최대 5바이트(35비트)까지만 허용한다.
 * (언어/문법 설명) raw[index++] 는 현재 index 로 읽고 나서 1 증가(후위 증가). return {value, index}; 는 pair 를 중괄호로 만든다.
 */
std::pair<std::uint64_t, std::size_t> uleb(ByteView raw, std::size_t index) {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 35; shift += 7) {
        if (index >= raw.size()) {
            throw DecodeError("Truncated ULEB128");
        }
        std::uint8_t byte = raw[index++];
        value |= static_cast<std::uint64_t>(byte & 0x7F) << shift;
        if (byte < 0x80) {
            return {value, index};
        }
    }
    throw DecodeError("ULEB128 exceeds five bytes");
}

std::pair<std::vector<std::uint64_t>, std::size_t> read_varuint64_fields(ByteView body, std::size_t offset,
                                                                        std::size_t count) {
    std::vector<std::uint64_t> values;
    values.reserve(count);
    for (std::size_t field = 0; field < count; ++field) {
        std::size_t start = offset;
        unsigned __int128 value = 0;  // (언어/문법 설명) 64비트를 넘는 값(10바이트 varint 는 최대 70비트)을 검사하려고 128비트 정수(GCC 확장)에 모은다.
        bool done = false;
        for (int shift = 0; shift < 70; shift += 7) {
            if (offset >= body.size()) {
                throw DecodeError("가변 길이 정수 잘림");
            }
            std::uint8_t byte = body[offset++];
            value |= static_cast<unsigned __int128>(byte & 127) << shift;
            if (byte < 128) {
                // 두 바이트 이상인데 마지막 바이트가 0 이면 더 짧게 쓸 수 있는 값이라 정상 인코딩이 아니다.
                if (value > 0xFFFFFFFFFFFFFFFFULL || (offset - start > 1 && byte == 0)) {
                    throw DecodeError("가변 길이 정수 범위 또는 형식 불일치");
                }
                values.push_back(static_cast<std::uint64_t>(value));
                done = true;
                break;
            }
        }
        if (!done) {
            throw DecodeError("가변 길이 정수 한도 초과");
        }
    }
    return {std::move(values), offset};
}

// (앱으로서 설명) 0x03EE 본문 = [개수 1B] + 개수 × [id varint][x varint][y varint][추가 1B]. 결과의 updates 목록이 상태 계층의 좌표 갱신이 된다.
Json position_updates(ByteView body) {
    if (body.empty()) {
        throw DecodeError("03EE 객체 개수 누락");
    }
    std::size_t offset = 1;
    Json updates = Json::array();
    for (int record = 0; record < body[0]; ++record) {
        std::uint64_t values[3];
        for (auto& value : values) {  // (언어/문법 설명) auto& 로 배열 원소를 참조로 받아 직접 값을 채운다(auto 만 쓰면 복사본에 써서 원본이 안 바뀐다).
            auto [read, end] = uleb(body, offset);
            if (read > 0xFFFFFFFFULL || (end - offset > 1 && body[end - 1] == 0)) {
                throw DecodeError("03EE 가변 길이 정수 형식 불일치");
            }
            value = read;
            offset = end;
        }
        if (offset >= body.size()) {
            throw DecodeError("03EE 레코드 끝 바이트 누락");
        }
        updates.push_back(Json{{"entity_id", values[0]},
                               {"x_candidate", values[1]},
                               {"y_candidate", values[2]},
                               {"extra_byte", body[offset]}});
        offset += 1;
    }
    if (offset != body.size()) {
        throw DecodeError("03EE 본문 길이 불일치");
    }
    Json result = obj("entity_position_updates");
    result["count"] = updates.size();
    result["updates"] = std::move(updates);
    return result;
}

// (앱으로서 설명) 전투 진입·결과 스냅샷 속 슬롯별 누적 경험치를 찾아 experience_by_slot 으로 붙인다. track_battle_experience 가 전후 차이로 획득량을 계산한다. 형식이 의심스러우면 아무것도 하지 않는다(조용한 실패가 맞는 곳).
void experience_fields(ByteView body, Json& result) {
    const std::string kind = result.value("kind", "");
    std::vector<std::uint64_t> raw;
    std::optional<std::vector<std::uint64_t>> slots;
    std::uint64_t expected = 0;
    try {
        if (kind == "battle_entry_candidate" && result.contains("occupied_slots_candidate") &&
            (result["occupied_slots_candidate"] == 10 || result["occupied_slots_candidate"] == 12)) {
            // 진입 스냅샷은 body offset 98 부터 슬롯당 27개 가변 정수가 12슬롯분 이어지고, 슬롯의 index 2 값이 경험치로 보인다.
            auto [fields, end] = read_varuint64_fields(body, 98, 12 * 27);
            slots.emplace();  // (언어/문법 설명) optional::emplace(): 안에 빈 vector 를 새로 만들어 "값 있음" 상태로 만든다.
            const Json& types = result["types_raw"];
            for (std::size_t index = 0; index < types.size(); ++index) {
                if (types[index] != 0) {
                    slots->push_back(index + 1);
                }
            }
            for (std::uint64_t slot : *slots) {
                raw.push_back(fields[(slot - 1) * 27 + 2]);
            }
            expected = result["occupied_slots_candidate"].get<std::uint64_t>();
        } else if (kind == "battle_result_snapshot_candidate" &&
                   (result["roster_slots_candidate"] == 10 || result["roster_slots_candidate"] == 12)) {
            // 결과 스냅샷은 끝에서부터 첫 슬롯 34개 + 나머지 슬롯당 16개 가변 정수가 본문 끝까지 이어진다고 본다.
            // 바이트 값이 128 미만인 자리(가변 정수의 끝 바이트)를 세어 시작 위치를 뒤에서 거꾸로 찾는다.
            std::uint64_t roster = result["roster_slots_candidate"].get<std::uint64_t>();
            std::size_t count = 34 + (roster - 1) * 16;
            std::vector<std::size_t> ends;
            for (std::size_t i = 0; i < body.size(); ++i) {
                if (body[i] < 128) {
                    ends.push_back(i);
                }
            }
            if (ends.size() <= count || ends.back() != body.size() - 1) {
                return;
            }
            auto [fields, end] = read_varuint64_fields(body, ends[ends.size() - count - 1] + 1, count);
            if (end != body.size()) {
                return;
            }
            raw.push_back(fields[2]);
            for (std::size_t i = 36; i < fields.size(); i += 16) {
                raw.push_back(fields[i]);
            }
            expected = roster;
        } else {
            return;
        }
    } catch (const DecodeError&) {  // (언어/문법 설명) 예외 변수를 쓰지 않으면 이름을 생략할 수 있다.
        return;
    }
    // 경험치 후보 값이 모두 짝수여야 한다는 조건이 잘못 잡은 경계를 거르는 검사 역할을 한다.
    if (raw.size() != expected) {
        return;
    }
    for (std::uint64_t value : raw) {
        if (value % 2) {
            return;
        }
    }
    Json halves = Json::array();
    for (std::uint64_t value : raw) {
        halves.push_back(value / 2);
    }
    result["experience_by_slot"] = std::move(halves);
    if (slots) {
        result["experience_slots"] = *slots;
    }
}

// (개발지식을 위한 설명) 오프라인 해석기(Python gersang_pcap_offline_decoder)의 최소 해석. 실시간 decode 의 폴백이며 0x03FD 이름 메시지처럼 일부는 여기서만 해석된다.
DecodeMessageOutput decode_message(ByteView raw, Direction direction, int port) {
    DecodeMessageOutput out;
    if (le(sub(raw, 0, 2)) != raw.size()) {
        throw DecodeError("Message length mismatch");
    }
    bool s2c_game = direction == Direction::S2C && port == 8000;
    if (s2c_game) {
        if (raw.size() < 7 || raw[2] != 0) {
            throw DecodeError("Invalid S2C header");
        }
        out.opcode = static_cast<std::uint32_t>(le(sub(raw, 3, 7)));
        out.body = sub(raw, 7);
    } else {
        out.body = sub(raw, 2);
    }
    const ByteView body = out.body;
    const std::size_t n = raw.size();
    const std::optional<std::uint32_t> opcode = out.opcode;
    if (opcode == 0x03EEu) {  // (언어/문법 설명) optional<uint32_t> == 정수 비교: optional 이 비어 있으면 false, 값이 있으면 그 값과 비교한다. u 접미사는 unsigned 리터럴.
        // 0x03EE 위치 갱신: 여기서는 id 만 ULEB128 이고 x·y·추가값을 각 1바이트로 읽는다(실시간 position_updates 와 다르다).
        if (body.empty()) {
            throw DecodeError("Missing entity count");
        }
        std::size_t count = body[0];
        std::size_t i = 1;
        Json updates = Json::array();
        for (std::size_t k = 0; k < count; ++k) {
            auto [entity, next] = uleb(body, i);
            i = next;
            if (i + 3 > body.size()) {
                throw DecodeError("Truncated 03EE record");
            }
            updates.push_back(Json{{"entity_id", entity},
                                   {"x_candidate", body[i]},
                                   {"y_candidate", body[i + 1]},
                                   {"extra_byte", body[i + 2]}});
            i += 3;
        }
        if (i != body.size()) {
            throw DecodeError("03EE trailing " + std::to_string(body.size() - i) + " bytes");
        }
        out.result = obj("entity_position_updates", true);
        out.result["count"] = count;
        out.result["updates"] = std::move(updates);
    } else if (opcode == 0x03FDu && n == 75) {
        // 0x03FD 75바이트: raw[11:15] 객체 id, raw[15:36] 이름, raw[36:51] 소속 후보(cp949).
        std::uint64_t ident = le(sub(raw, 11, 15));
        out.result = obj("entity_name_or_metadata");
        out.result["id_u32_candidate"] = ident;
        out.result["id_low16"] = ident & 0xFFFF;
        out.result["name_cp949"] = c949(sub(raw, 15, 36));
        out.result["affiliation_cp949_candidate"] = c949(sub(raw, 36, 51));
        out.result["tail_raw_hex"] = to_hex(sub(raw, 51));
    } else if (opcode == 0x1F82u && n == 75) {
        // 0x1F82 75바이트: 보낸이 20바이트, 채널 1바이트, 본문(cp949). 실시간 해석은 이 opcode 를 무시한다.
        out.result = obj("chat_candidate");
        out.result["sender_cp949"] = c949(sub(raw, 7, 27));
        out.result["channel_byte_candidate"] = raw[27];
        out.result["text_cp949"] = c949(sub(raw, 28));
    } else if (opcode == 0x044Cu && n == 11) {
        std::uint64_t ident = le(body);
        out.result = obj("entity_id_candidate", true);
        out.result["id_u32"] = ident;
        out.result["id_low16"] = ident & 0xFFFF;
    } else if (opcode == 0x30B2u && n == 15) {
        out.result = obj("state_pair_candidate");
        out.result["u32_0"] = le(sub(body, 0, 4));
        out.result["u32_1"] = le(sub(body, 4, 8));
    } else if (direction == Direction::C2S && port == 8000 && n >= 72 && (n - 72) % 44 == 0) {
        std::uint8_t xor_value = 0;
        for (std::uint8_t b : body) {
            xor_value ^= b;  // (개발지식을 위한 설명) 모든 바이트의 XOR 은 간단한 체크섬처럼 쓰인다(진단용 표시).
        }
        out.result = obj("structured_repeated_template_candidate");
        out.result["repeated_blocks"] = (n - 28) / 44;
        out.result["fixed16_candidate"] = to_hex(sub(body, 1, 17));
        out.result["xor_of_body"] = xor_value;
    } else if (direction == Direction::C2S && port == 8000 && n == 12) {
        std::uint8_t xor_value = 0;
        for (std::uint8_t b : body) {
            xor_value ^= b;
        }
        out.result = obj("short_c2s_candidate");
        out.result["xor_of_body"] = xor_value;
    } else {
        out.result = obj("unknown");
    }
    return out;
}

// (앱으로서 설명) 해석의 공개 입구. 4011 → C2S 8000 → S2C 8000 순으로 해당 해석기에 맡기고, 어느 것도 아니면 unknown.
DecodeOutput decode(ByteView raw, Direction direction, int port, std::optional<std::uint32_t> player_id,
                    const GameLookup& lookup) {
    DecodeOutput out;
    if (port == 4011 && decode_4011(raw, direction, lookup, out)) {
        return out;
    }
    if (direction == Direction::C2S && port == 8000 && decode_c2s_8000(raw, out)) {
        return out;
    }
    // 여기부터는 S2C 8000 만 다룬다. 나머지 방향·포트는 구조를 모르는 메시지다.
    if (direction != Direction::S2C || port != 8000) {
        out.result = obj("unknown");
        return out;
    }
    return decode_s2c_8000(raw, player_id, lookup);
}

}  // namespace pi::interpret::packet
