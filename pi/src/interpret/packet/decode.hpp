/*
 * [파일 개요] decode.hpp — 게임 메시지 한 개(바이트) → 의미(JSON) 해석 함수 선언
 *
 * (앱으로서 설명) MonitorDecoder::drain 이 길이로 잘라 낸 메시지 하나를 decode() 에 넘긴다. decode 는 방향(S2C/C2S)과
 *   포트(8000 본 연결 / 4011 보조 연결)로 크게 나누고, S2C 8000 은 opcode(메시지 종류 번호)로 다시 나눠
 *   {"kind": "battle_entry_candidate", "complete": false, ...} 같은 JSON 을 만든다.
 *   kind 이름 끝의 _candidate 는 "관찰로 추정한 해석"이라는 표시다(공식 문서가 없는 프로토콜이므로).
 *
 * (개발지식을 위한 설명)
 *   - opcode: 메시지 헤더에 실린 "이 메시지가 무엇인지" 번호. 해석기는 opcode + 본문 길이 + 고정 바이트 패턴으로 구조를 확인한다.
 *   - XOR 마스킹: 클라이언트→서버(C2S 8000) 본문은 17바이트 키 "gerAksang54876321" 을 반복 XOR 한 상태로 전송된다.
 *     XOR 은 두 번 하면 원래대로 돌아오므로(a ^ k ^ k == a) 같은 키로 한 번 더 XOR 하면 풀린다. 암호가 아니라 단순 난독화다.
 *   - ULEB128/varint: 7비트씩 끊어 저장하고 최상위 비트(0x80)를 "다음 바이트 있음" 표시로 쓰는 가변 길이 정수 인코딩.
 *     작은 수는 1바이트로 표현되어 좌표·id 처럼 대부분 작은 값을 압축한다(protobuf 와 같은 방식).
 */
// 재조립된 게임 메시지 하나를 해석하는 순수 함수들입니다(Python packet_monitor_core.decode 와 오프라인 decode_message).
// 메시지 구조는 관찰한 트래픽을 역분석한 것이라 대부분의 kind 에 _candidate 가 붙고, 결과는 Python dict 와 같은 키의 JSON 이다.
// 바이트 위치·조건·오류 문구가 Python 과 같아야 골든 비교(tests/data/packet)를 통과한다.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "bytes.hpp"
#include "game_lookup.hpp"
#include "messages/packet.hpp"

namespace pi::interpret::packet {

using msg::Direction;

// SHORT_CLIENT_MASK 는 C2S 8000 포트 메시지의 raw[3:] 에 반복 XOR 된 17바이트 키입니다("gerAksang54876321").
// 클라이언트 요청 본문이 이 키로 가려져 있어, 이것으로 풀어야 opcode·값을 읽을 수 있다(관찰로 얻은 값).
// (언어/문법 설명) inline constexpr 변수(C++17): 헤더에 정의해도 프로그램 전체에서 하나만 존재하는 컴파일 시간 상수. 문자 리터럴 'g' 는 uint8_t 로 변환되어 들어간다.
inline constexpr std::array<std::uint8_t, 17> SHORT_CLIENT_MASK = {
    'g', 'e', 'r', 'A', 'k', 's', 'a', 'n', 'g', '5', '4', '8', '7', '6', '3', '2', '1'};

// is_monster_type 은 엔티티 레코드의 type 바이트가 몬스터로 보는 값(0x44·0x48·0x49·0x4A·0x4D)인지 봅니다.
// 22바이트 압축 엔티티 레코드를 다른 바이트열과 가르는 판정 기준입니다(Python MONSTER_TYPE_CANDIDATES).
bool is_monster_type(std::uint64_t code);

// DecodeOutput 은 decode 의 (opcode 또는 None, 결과 dict 또는 None) 입니다.
// result 가 비어 있으면 기록하지 않는 메시지(keepalive·무시 opcode)다.
// (언어/문법 설명) optional 두 개로 "opcode 없음(S2C 8000 아님)", "결과 없음(기록하지 않는 메시지)"을 각각 표현한다.
struct DecodeOutput {
    std::optional<std::uint32_t> opcode;
    std::optional<Json> result;
};

// decode 는 메시지 하나를 방향·서버 포트에 맞춰 해석합니다(Python decode).
// 구조가 맞지 않으면 DecodeError 를 던진다. player_id 는 이 연결의 본캐 객체 id 로 0x0407 에서 본캐 레코드를 고를 때 쓴다.
DecodeOutput decode(ByteView raw, Direction direction, int port, std::optional<std::uint32_t> player_id,
                    const GameLookup& lookup);

// DecodeMessageOutput 은 decode_message 의 (opcode, 본문, 해석 dict) 입니다.
// 본문은 raw 를 가리키는 조각이라 raw 보다 오래 쓰면 안 된다.
// (개발지식을 위한 설명) body 는 ByteView(span)라 raw 를 가리킨다. raw 가 사라진 뒤 body 를 쓰면 해제된 메모리를 읽는 버그(use-after-free)가 된다.
struct DecodeMessageOutput {
    std::optional<std::uint32_t> opcode;
    ByteView body;
    Json result;
};

// decode_message 는 오프라인 해석기의 최소 구조 해석입니다(Python gersang_pcap_offline_decoder.decode_message).
// decode 가 모르는 S2C opcode 를 넘겨 받는다. 선언 길이 불일치·헤더 오류·잘린 레코드는 DecodeError.
DecodeMessageOutput decode_message(ByteView raw, Direction direction, int port);

// uleb 는 raw[index:] 의 ULEB128 정수 하나를 읽어 (값, 다음 index) 를 돌려줍니다(5바이트까지).
// id·좌표가 이 형식으로 실려 있다. 잘리거나 5바이트를 넘으면 DecodeError.
// (언어/문법 설명) std::pair 로 두 값을 함께 돌려준다. 받는 쪽은 auto [value, next] = uleb(...) 로 풀어 쓴다.
std::pair<std::uint64_t, std::size_t> uleb(ByteView raw, std::size_t index);

// read_varuint64_fields 는 body[offset:] 에서 64비트 가변 정수 count 개를 읽어 (값 목록, 끝 offset) 을 돌려줍니다.
// 경험치처럼 64비트 값을 읽어야 해 uleb 와 따로 둔다. 잘림·10바이트 초과·64비트 초과·비최소 인코딩은 DecodeError.
std::pair<std::vector<std::uint64_t>, std::size_t> read_varuint64_fields(ByteView body, std::size_t offset,
                                                                        std::size_t count);

// position_updates 는 0x03EE 본문(개수 + [id, x, y 가변 정수 + 1바이트] 반복)을 위치 갱신 목록으로 해석합니다.
// 오프라인 해석기와 달리 x·y 도 가변 정수로 읽는다. 32비트 초과·비최소 인코딩·길이 불일치는 DecodeError.
Json position_updates(ByteView body);

// experience_fields 는 전투 진입·결과 스냅샷 본문에서 슬롯별 누적 경험치를 찾아 result 에 더합니다.
// 증가량(track_battle_experience)을 내려면 전투 전후의 같은 값이 필요하다. 형식이 맞지 않으면 아무것도 더하지 않는다.
void experience_fields(ByteView body, Json& result);

// py_round1 은 Python round(x, 1) 입니다.
// 지연(ms) 표시가 Python 과 같은 값이어야 해서, 정확한 2진 값 기준 짝수 반올림으로 소수 한 자리에 맞춥니다.
double py_round1(double x);

}  // namespace pi::interpret::packet
