/*
 * [파일 개요] typed_event.cpp — kind 이름 → 변환 함수 표(dispatch table) 구현
 *
 * (앱으로서 설명) 여기 적힌 kind 들이 곧 "상태 계층이 판단에 쓰는 패킷 사건 목록"이다(ARCHITECTURE §7.1 의 표와 같다).
 *   예) entity_position_updates → 몬스터·캐릭터 좌표 갱신, battle_entry_candidate → 전투 진입, satiety_candidate → 포만감,
 *   battle_rejection_response → 전투 거절(코드 14 면 모든 자동 입력 정지). 새 사건을 상태 계층에 알리려면 여기에 한 줄 더한다.
 *
 * (개발지식을 위한 설명) 긴 if-else 대신 "이름 → 함수" 해시 표를 쓰면 분기 순서에 의미가 없어지고 항목 추가가 쉽다(테이블 주도 설계).
 *   JSON 에서 값이 없거나 타입이 다르면 예외 대신 nullopt/0 으로 처리한다(해석이 부분적이어도 상태 갱신은 계속되게).
 */
#include "typed_event.hpp"

#include <functional>
#include <unordered_map>

namespace pi::interpret::packet {

namespace {

// number 는 fields[key] 가 숫자면 그 값을 정수로, 아니면 nullopt 를 돌려줍니다.
// Python dict 에 키가 없거나 None 인 경우를 같은 "값 없음" 으로 다루려고 둡니다.
// (언어/문법 설명) std::nullopt 는 "값 없는 optional"을 뜻하는 상수. return std::nullopt; 로 빈 optional 을 돌려준다.
std::optional<std::int64_t> number(const Json& fields, const char* key) {
    if (!fields.is_object()) {
        return std::nullopt;
    }
    auto it = fields.find(key);
    if (it == fields.end()) {
        return std::nullopt;
    }
    if (it->is_number_unsigned()) {  // (언어/문법 설명) it-> 는 (*it). 의 줄임. nlohmann::json 은 음이 아닌 정수를 unsigned 로, 음수를 integer 로 따로 저장해 둘 다 확인한다.
        return static_cast<std::int64_t>(it->get<std::uint64_t>());
    }
    if (it->is_number_integer()) {
        return it->get<std::int64_t>();
    }
    if (it->is_boolean()) {
        return it->get<bool>() ? 1 : 0;
    }
    return std::nullopt;
}

// opt_int 는 number 를 int 폭으로 자른 값입니다.
// 메시지 계약의 좌표·type 필드가 optional<int> 라서 둡니다.
std::optional<int> opt_int(const Json& fields, const char* key) {
    auto value = number(fields, key);
    return value ? std::optional<int>(static_cast<int>(*value)) : std::nullopt;
}

// u32 는 number 를 32비트로 자른 값입니다(없으면 0).
// 엔티티 id 처럼 항상 있는 필드를 간단히 읽으려고 둡니다.
std::uint32_t u32(const Json& fields, const char* key) {
    return static_cast<std::uint32_t>(number(fields, key).value_or(0));
}

// entity_ref 는 엔티티 dict 하나(entity_id, x_candidate, ...)를 EntityRef 로 바꿉니다.
// 위치 갱신·내장 엔티티·압축 엔티티가 같은 키를 써서 한 함수로 읽는다.
msg::EntityRef entity_ref(const Json& entry) {
    msg::EntityRef ref;
    ref.entity_id = u32(entry, "entity_id");
    ref.x = opt_int(entry, "x_candidate");
    ref.y = opt_int(entry, "y_candidate");
    ref.type_raw = opt_int(entry, "type_raw");
    ref.subtype_raw = opt_int(entry, "subtype_raw");
    return ref;
}

// entity_list 는 fields[key] 배열을 EntityRef 목록으로 바꿉니다(없으면 빈 목록).
// embedded_entities·compact_entities·updates 를 읽는 데 씁니다.
std::vector<msg::EntityRef> entity_list(const Json& fields, const char* key) {
    std::vector<msg::EntityRef> list;
    auto it = fields.find(key);
    if (it != fields.end() && it->is_array()) {
        for (const Json& entry : *it) {
            list.push_back(entity_ref(entry));
        }
    }
    return list;
}

// number_list 는 fields[key] 배열의 정수들을 T 로 바꿉니다(없으면 빈 목록).
// types_raw·experience_slots·experience_gains 를 읽는 데 씁니다.
/*
 * (언어/문법 설명) 함수 템플릿: T 자리에 int·uint32_t·int64_t 등 어떤 타입이든 넣어 같은 코드를 재사용한다.
 *   number_list<int>(f, "types_raw") 처럼 호출 때 타입을 꺾쇠로 지정하면 컴파일러가 그 타입용 함수를 만들어 준다(인스턴스화).
 */
template <class T>
std::vector<T> number_list(const Json& fields, const char* key) {
    std::vector<T> list;
    auto it = fields.find(key);
    if (it != fields.end() && it->is_array()) {
        for (const Json& value : *it) {
            if (value.is_number_unsigned()) {
                list.push_back(static_cast<T>(value.get<std::uint64_t>()));
            } else if (value.is_number_integer()) {
                list.push_back(static_cast<T>(value.get<std::int64_t>()));
            }
        }
    }
    return list;
}

// Converter 는 kind 하나를 Decoded 로 바꾸는 함수입니다.
// kind 이름 → 변환 표로 두어 분기 순서에 의미가 없게 합니다.
// (언어/문법 설명) Json 을 받아 msg::Decoded(variant)를 돌려주는 호출 가능한 것의 타입. 아래 표의 람다들이 여기에 담긴다.
using Converter = std::function<msg::Decoded(const Json&)>;

// converters 는 상태 계층이 쓰는 kind 의 변환 표입니다.
// 여기에 없는 kind 는 OtherKind 가 된다(상태 계층은 fields 를 읽지 않는다).
/*
 * (언어/문법 설명) 함수 안 static const 표: 처음 호출 때 한 번만 만들어진다(스레드 안전 초기화). unordered_map 은 해시 표라 찾기가 평균 O(1).
 *   각 항목 {"kind", [](const Json& f) { ... }} 은 (키, 람다) 쌍이다. 람다가 캡처하는 것이 없어 []로 시작한다.
 *   msg::Decoded(msg::X{...}) 는 struct X 를 집합 초기화(aggregate initialization)로 만들어 variant 에 담는 식이다.
 */
const std::unordered_map<std::string, Converter>& converters() {
    static const std::unordered_map<std::string, Converter> table = {
        {"player_id_candidate", [](const Json& f) { return msg::Decoded(msg::PlayerIdCandidate{u32(f, "entity_id")}); }},
        {"character_selection_candidate", [](const Json&) { return msg::Decoded(msg::CharacterSelectionCandidate{}); }},
        {"secondary_login_screen_candidate",
         [](const Json&) { return msg::Decoded(msg::SecondaryLoginScreenCandidate{}); }},
        {"secondary_login_transition_candidate",
         [](const Json&) { return msg::Decoded(msg::SecondaryLoginTransitionCandidate{}); }},
        {"game_entry_candidate", [](const Json&) { return msg::Decoded(msg::GameEntryCandidate{}); }},
        // (앱으로서 설명) 맵 이동: 새 맵 이름, 내 캐릭터가 들어간 엔티티 id·좌표, 함께 실린 주변 엔티티 목록. 상태 계층이 월드를 새로 채운다.
        {"map_transition_candidate",
         [](const Json& f) {
             msg::MapTransitionCandidate event;
             auto name = f.find("map_name_candidate");
             if (name != f.end() && name->is_string()) {
                 event.map_name = name->get<std::string>();
             }
             if (auto entry = number(f, "entry_entity_id")) {  // (언어/문법 설명) if (선언) 형태: optional 을 선언하고 바로 값이 있는지 검사한다. 변수 범위가 if 안으로 제한된다.
                 event.entry_entity_id = static_cast<std::uint32_t>(*entry);
             }
             event.x = opt_int(f, "x_candidate");
             event.y = opt_int(f, "y_candidate");
             event.embedded_entities = entity_list(f, "embedded_entities");
             event.compact_entities = entity_list(f, "compact_entities");
             return msg::Decoded(std::move(event));
         }},
        {"entity_position_updates",
         [](const Json& f) { return msg::Decoded(msg::EntityPositionUpdates{entity_list(f, "updates")}); }},
        {"entity_detail_candidate", [](const Json& f) { return msg::Decoded(msg::EntityDetailCandidate{entity_ref(f)}); }},
        {"entity_container_candidate",
         [](const Json& f) {
             return msg::Decoded(
                 msg::EntityContainerCandidate{entity_list(f, "embedded_entities"), entity_list(f, "compact_entities")});
         }},
        {"entity_name_or_metadata",
         [](const Json& f) {
             msg::EntityNameOrMetadata event;
             event.id_u32 = u32(f, "id_u32_candidate");
             event.name = f.value("name_cp949", std::string());
             if (auto id = number(f, "player_id_by_name")) {
                 event.player_id_by_name = static_cast<std::uint32_t>(*id);
             }
             return msg::Decoded(std::move(event));
         }},
        {"entity_update_candidate",
         [](const Json& f) { return msg::Decoded(msg::EntityUpdateCandidate{u32(f, "entity_id")}); }},
        {"entity_id_candidate",
         [](const Json& f) {
             return msg::Decoded(
                 msg::EntityIdCandidate{u32(f, "id_u32"), static_cast<std::uint16_t>(u32(f, "id_low16"))});
         }},
        {"battle_wait_signal_candidate",
         [](const Json& f) { return msg::Decoded(msg::BattleWaitSignalCandidate{u32(f, "entity_id")}); }},
        {"battle_roster_candidate",
         [](const Json& f) {
             return msg::Decoded(msg::BattleRosterCandidate{u32(f, "entity_id"), number_list<int>(f, "types_raw")});
         }},
        {"battle_participants_candidate",
         [](const Json& f) { return msg::Decoded(msg::BattleParticipantsCandidate{number_list<int>(f, "types_raw")}); }},
        {"battle_entry_candidate",
         [](const Json& f) {
             return msg::Decoded(msg::BattleEntryCandidate{opt_int(f, "battle_marker"), number_list<int>(f, "types_raw")});
         }},
        {"battle_end_candidate",
         [](const Json& f) {
             return msg::Decoded(
                 msg::BattleEndCandidate{entity_list(f, "embedded_entities"), entity_list(f, "compact_entities")});
         }},
        {"battle_end_notice_candidate",
         [](const Json& f) {
             return msg::Decoded(
                 msg::BattleEndNoticeCandidate{entity_list(f, "embedded_entities"), entity_list(f, "compact_entities")});
         }},
        {"battle_result_snapshot_candidate",
         [](const Json& f) {
             msg::BattleResultSnapshotCandidate event;
             event.experience_total = number(f, "experience_total");
             event.experience_slots = number_list<int>(f, "experience_slots");
             event.experience_gains = number_list<std::int64_t>(f, "experience_gains");
             event.embedded_entities = entity_list(f, "embedded_entities");
             event.compact_entities = entity_list(f, "compact_entities");
             return msg::Decoded(std::move(event));
         }},
        {"satiety_candidate", [](const Json& f) { return msg::Decoded(msg::SatietyCandidate{opt_int(f, "current")}); }},
        // (앱으로서 설명) 전투모드 켜짐/꺼짐(S2C 0x0619). 꺼져 있으면 필드 몬스터를 클릭해도 전투가 시작되지 않으므로 Hunter 가 A/F 키로 준비한다.
        {"combat_mode",
         [](const Json& f) {
             return msg::Decoded(msg::CombatMode{u32(f, "entity_id"), number(f, "combat").value_or(0) != 0});
         }},
        {"battle_start_request_candidate", [](const Json&) { return msg::Decoded(msg::BattleStartRequestCandidate{}); }},
        {"battle_rejection_notice_candidate",
         [](const Json& f) {
             msg::BattleRejectionNoticeCandidate event;
             auto values = number_list<std::uint32_t>(f, "values_raw");
             if (values.size() >= 2) {
                 event.first = values[0];
                 event.second = values[1];
             }
             return msg::Decoded(event);
         }},
        // (앱으로서 설명) evidence.cpp 의 교차 확인으로 확정된 전투 거절. code_raw==14 면 판단 계층이 모든 입력을 멈추고 화면 사진을 남긴다.
        {"battle_rejection_response",
         [](const Json& f) {
             return msg::Decoded(msg::BattleRejectionResponse{static_cast<int>(number(f, "code_raw").value_or(0))});
         }},
        {"client_movement_candidate", [](const Json&) { return msg::Decoded(msg::ClientMovementCandidate{}); }},
    };
    return table;
}

}  // namespace

// (앱으로서 설명) PacketInterpreter::publish_record 가 부르는 공개 함수. 표에 없으면 OtherKind(상태 계층이 무시하는 사건).
msg::Decoded to_decoded(const std::string& kind, const Json& fields) {
    if (!fields.is_object()) {
        return msg::OtherKind{};
    }
    auto it = converters().find(kind);
    return it == converters().end() ? msg::Decoded(msg::OtherKind{}) : it->second(fields);  // (언어/문법 설명) it->second 는 map 원소의 값(Converter). 뒤에 (fields) 를 붙여 그 함수를 호출한다.
}

}  // namespace pi::interpret::packet
