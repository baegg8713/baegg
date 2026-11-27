/*
 * [파일 개요] evidence.hpp — "앞뒤 메시지를 대조해야 알 수 있는 의미"를 판정하는 상태 객체들
 *
 * (앱으로서 설명) 패킷 하나만 봐서는 확정할 수 없는 사건이 있다. 가장 중요한 예가 "전투 거절 14"다:
 *   [C2S 전투 요청] → 0.1초 안에 [S2C 0x3239 필드 이벤트] → TCP 상 바로 이어 붙은 [S2C 0x03F0 짧은 응답, 코드 14]
 *   이 세 개가 순서대로 맞아야 거절로 확정한다. 확정되면 kind 가 battle_rejection_response 로 바뀌고, 상태 계층 → 판단 계층이
 *   모든 자동 입력을 멈춘다(ARCHITECTURE §9.4). 이 밖에 엔티티 표본 일치로 좌표 찾기, 처치 수 추정, 이름으로 본캐 id 찾기,
 *   전투 전후 경험치 증가량 계산을 한다. 모두 MonitorDecoder::drain 이 메시지마다 부른다.
 *
 * (개발지식을 위한 설명) 역분석(reverse engineering)한 프로토콜은 메시지 구조를 100% 알지 못한다. 그래서
 *   "시간 창(time window) + 순서 + TCP seq 연속성" 같은 정황 증거를 묶어 판단하는 방식(상관 분석, correlation)을 쓴다.
 *   메모리가 무한히 늘지 않게 LRU(Least Recently Used) 캐시로 엔티티 표본 수를 4096 키로 제한한다.
 */
// 메시지 하나로는 확정할 수 없는 의미를 앞뒤 메시지와 대조해 보강하는 상태들입니다.
// Python packet_monitor_core 의 PacketEvidence(연결별 교차 확인), PlayerIdentity(이름으로 본캐 id 찾기),
// track_battle_experience(전투 전후 경험치 비교)를 옮겼다. 모두 해석 스레드 하나에서만 쓰므로 락이 없다.
#pragma once

#include <array>
#include <cstdint>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "bytes.hpp"
#include "game_lookup.hpp"
#include "messages/packet.hpp"

namespace pi::interpret::packet {

// EntityMatch 는 본문 안에서 찾은 엔티티 레코드 하나입니다(body_offset, length, id, x, y, type, subtype).
// find_embedded·adjacent_compact_entities 의 결과이고 decoded 에는 같은 키의 dict 로 들어간다.
// (앱으로서 설명) 메시지 본문 속에서 찾아낸 엔티티(몬스터·캐릭터) 하나: id, 맵 좌표(x,y), 유형 바이트. 상태 계층이 월드의 엔티티 표를 채우는 데 쓴다(typed_event 의 EntityRef 로 변환).
struct EntityMatch {
    std::size_t body_offset = 0;
    std::size_t length = 0;
    std::uint32_t entity_id = 0;
    std::uint16_t x = 0;
    std::uint16_t y = 0;
    std::uint8_t type_raw = 0;
    std::uint8_t subtype_raw = 0;
};

// to_json 은 EntityMatch 를 Python dict 와 같은 키의 JSON 으로 바꿉니다.
// decoded 의 embedded_entities·compact_entities 가 Python 과 같아야 골든 비교가 된다.
Json to_json(const EntityMatch& entity);

// PacketEvidence 는 한 S2C 연결에서 앞서 받은 메시지와 대조해 지금 메시지의 필드를 확인·보강합니다.
// 전투 거절("전투 요청 → 0.1초 안의 0x3239 → 바로 이어진 0x03F0 코드 14"), 내장 엔티티, 처치 수를 앞뒤 관계로 판단하기 위해서다.
// 연결별 Stream 마다 하나씩 있다. 시각은 패킷 epoch 초.
/*
 * (개발지식을 위한 설명) 멤버의 의미:
 *   last_battle_request_ — 마지막 C2S 전투 요청 시각. event_candidate_ — 그 직후의 0x3239(다음 메시지 하나에만 유효).
 *   objects_/order_ — 엔티티 표본 LRU 캐시. roster_/battle_ — 전투 로스터·진입 기록. attack_patterns_ — 처치 수 추정용 집합.
 * (언어/문법 설명) static 멤버 함수(adjacent_compact_entities)는 객체 상태를 쓰지 않으므로 this 없이 부를 수 있다.
 */
class PacketEvidence {
public:
    // observe_server 는 S2C 메시지 하나로 연결 상태를 갱신하고 decoded 에 판단 결과(battle_state 등)를 더합니다.
    // 짧은 전투 응답이 거절로 확정되면 decoded.kind 를 battle_rejection_response 로 바꾼다. seq 는 이 메시지 첫 바이트의 32비트 TCP seq.
    void observe_server(ByteView raw, Json& decoded, double stamp, std::optional<std::uint32_t> seq);

    // observe_client 는 같은 연결의 C2S 메시지로 전투 요청 시각·처치 수·복귀 표식 일치를 기록합니다.
    // 서버 응답과 짝을 지으려면 클라이언트 요청을 같은 PacketEvidence 에 남겨야 한다(drain 이 반대 방향 스트림의 것을 부른다).
    void observe_client(Json& decoded, double stamp);

    // find_embedded 는 body 안에서 앞서 본 0x03F9 엔티티 본문 표본과 같은 바이트열을 찾아 레코드 목록을 돌려줍니다.
    // 엔티티 구간 형식을 모두 알지 못해, 이미 아는 바이트열과의 일치로 위치·좌표를 얻는다. 한 offset 에서 가장 긴 표본을 쓴다.
    std::vector<EntityMatch> find_embedded(ByteView body) const;

    // adjacent_compact_entities 는 찾은 엔티티 앞뒤로 22바이트 간격으로 붙은 몬스터 레코드를 더 찾아 offset 순으로 돌려줍니다.
    // 처음 보는 몬스터는 표본 일치로 못 찾으므로 알려진 레코드를 기준점으로 이웃을 읽는다(같은 맵·몬스터 type·끝 7바이트 0).
    static std::vector<EntityMatch> adjacent_compact_entities(ByteView body, const std::vector<EntityMatch>& embedded);

private:
    // EventCandidate 는 전투 요청 직후의 0x3239 이벤트입니다(바로 다음 메시지 하나에만 유효).
    // (이벤트 시각, 이벤트 메시지 끝 seq, 요청→이벤트 ms, 이벤트 값) 을 들고 다음 0x03F0 과 이어 붙었는지 본다.
    struct EventCandidate {
        double stamp = 0;
        std::uint32_t end_seq = 0;
        double request_delay_ms = 0;
        Json values_raw;
    };

    // ObjectSamples 는 엔티티 앞 9바이트 키 → 최근 본문 표본(최대 4개, 최신이 앞)입니다.
    // LRU 순서(order)를 함께 들고 4096 키를 넘으면 가장 오래 안 본 것부터 버린다(메모리 상한).
    /*
     * (개발지식을 위한 설명) LRU 구현의 정석: 이중 연결 리스트(order_, 앞=오래됨 뒤=최근) + 해시 표(objects_: 키 → (리스트 위치, 값)).
     *   접근할 때 list::splice 로 노드를 맨 뒤로 O(1) 이동하고, 넘치면 front 를 지운다. 리스트 반복자는 다른 노드를 지우거나 옮겨도 유효하다.
     */
    std::list<std::string> order_;
    std::unordered_map<std::string, std::pair<std::list<std::string>::iterator, std::vector<std::string>>> objects_;

    std::optional<std::pair<double, std::string>> roster_;
    std::optional<std::pair<double, Json>> battle_;
    std::set<std::array<std::uint32_t, 4>> attack_patterns_;  // (언어/문법 설명) std::set 은 중복 없는 정렬 집합. array 는 operator< 가 있어 키로 쓸 수 있다. 크기 = 서로 다른 공격 대상 수.
    bool counting_attacks_ = false;
    std::optional<double> last_battle_request_;
    std::optional<EventCandidate> event_candidate_;
    std::optional<std::string> battle_state_;
    std::optional<Json> last_battle_rejection_;
};

// PlayerIdentity 는 보조 연결(4011)의 캐릭터 시작 이름을 최근 게임 진입 세션과 이어 본캐 객체 id 를 찾습니다.
// 본캐 id 를 알려 주는 0x061B 를 놓쳤을 때, 이름이 같은 0x03FD 엔티티 이름 메시지에서 id 를 얻으려는 보조 경로다.
// entries: (서버, 클라이언트 IP) → {세션: 게임 진입 시각}, names: 세션 → 캐릭터 이름. 시간 단위는 초.
// (앱으로서 설명) 본캐(내 캐릭터) id 를 아는 것은 중요하다: 상태 계층이 "어느 엔티티가 나인가"를 알아야 몬스터와의 거리를 계산할 수 있다.
class PlayerIdentity {
public:
    // observe 는 해석된 메시지 하나를 보고 진입 기록·이름표를 갱신하거나 decoded 에 player_id_by_name 을 더합니다.
    // 게임 진입 뒤 5초 안에 보조 연결의 이름이 오고 그 사이 진입한 세션이 하나뿐일 때만 이어, 다중 접속에서 잘못 잇지 않게 한다.
    void observe(std::int64_t session, msg::Direction direction, const std::pair<std::string, std::string>& peers,
                 double stamp, Json& decoded);

private:
    std::map<std::pair<std::string, std::string>, std::map<std::int64_t, double>> entries_;
    std::map<std::int64_t, std::string> names_;
};

// BattleExperience 는 세션 → (전투 표식, 진입 경험치, 슬롯) 입니다.
// 전투 진입과 결과 스냅샷 사이에 진입값을 들고 있어야 증가량을 낼 수 있어 둡니다.
// (언어/문법 설명) std::tuple 은 이름 없는 여러 값 묶음. 구조적 바인딩 auto [a, b, c] 로 풀어 쓴다.
using BattleExperience = std::map<std::int64_t, std::tuple<Json, std::vector<std::uint64_t>, Json>>;

// track_battle_experience 는 같은 세션의 전투 진입 경험치와 결과 스냅샷 경험치를 비교해 증가량을 decoded 에 더합니다.
// 증가량에 음수가 있으면 짝이 맞지 않은 것으로 보고 experience_comparison 만 남긴다. 캐릭터 선택·맵 전환은 보관값을 버린다.
void track_battle_experience(BattleExperience& active, std::int64_t session, Json& decoded);

}  // namespace pi::interpret::packet
