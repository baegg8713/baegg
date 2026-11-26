#include "typed_event.hpp"

#include <functional>
#include <unordered_map>

namespace pi::interpret::packet {

namespace {

// number 는 fields[key] 가 숫자면 그 값을 정수로, 아니면 nullopt 를 돌려줍니다.
// Python dict 에 키가 없거나 None 인 경우를 같은 "값 없음" 으로 다루려고 둡니다.
std::optional<std::int64_t> number(const Json& fields, const char* key) {
    if (!fields.is_object()) {
        return std::nullopt;
    }
    auto it = fields.find(key);
    if (it == fields.end()) {
        return std::nullopt;
    }
    if (it->is_number_unsigned()) {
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
using Converter = std::function<msg::Decoded(const Json&)>;

// converters 는 상태 계층이 쓰는 kind 의 변환 표입니다.
// 여기에 없는 kind 는 OtherKind 가 된다(상태 계층은 fields 를 읽지 않는다).
const std::unordered_map<std::string, Converter>& converters() {
    static const std::unordered_map<std::string, Converter> table = {
        {"player_id_candidate", [](const Json& f) { return msg::Decoded(msg::PlayerIdCandidate{u32(f, "entity_id")}); }},
        {"character_selection_candidate", [](const Json&) { return msg::Decoded(msg::CharacterSelectionCandidate{}); }},
        {"secondary_login_screen_candidate",
         [](const Json&) { return msg::Decoded(msg::SecondaryLoginScreenCandidate{}); }},
        {"secondary_login_transition_candidate",
         [](const Json&) { return msg::Decoded(msg::SecondaryLoginTransitionCandidate{}); }},
        {"game_entry_candidate", [](const Json&) { return msg::Decoded(msg::GameEntryCandidate{}); }},
        {"map_transition_candidate",
         [](const Json& f) {
             msg::MapTransitionCandidate event;
             auto name = f.find("map_name_candidate");
             if (name != f.end() && name->is_string()) {
                 event.map_name = name->get<std::string>();
             }
             if (auto entry = number(f, "entry_entity_id")) {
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
        {"battle_rejection_response",
         [](const Json& f) {
             return msg::Decoded(msg::BattleRejectionResponse{static_cast<int>(number(f, "code_raw").value_or(0))});
         }},
        {"client_movement_candidate", [](const Json&) { return msg::Decoded(msg::ClientMovementCandidate{}); }},
    };
    return table;
}

}  // namespace

msg::Decoded to_decoded(const std::string& kind, const Json& fields) {
    if (!fields.is_object()) {
        return msg::OtherKind{};
    }
    auto it = converters().find(kind);
    return it == converters().end() ? msg::Decoded(msg::OtherKind{}) : it->second(fields);
}

}  // namespace pi::interpret::packet
