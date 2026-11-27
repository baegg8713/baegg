// 테스트 전용: Python 레코드 dict(JSON) 를 타입 있는 PacketEvent 로 바꾸는 helper 와 사건 생성 helper 입니다.
// 상태 계층은 fields 를 읽지 않으므로, Python 레코드 형식의 골든 데이터를 넣으려면 decoded 를 타입으로 옮겨야 합니다.
/*
 * [파일 개요] tests/state/packet_json.hpp
 * (개발지식을 위한 설명) 골든 데이터의 Python 레코드(dict)를 C++ 의 타입 있는 사건으로 바꾸는 변환기다.
 *   운영 코드의 typed_event.cpp 와 비슷한 일을 하지만, 상태 테스트가 해석 계층을 링크하지 않도록 테스트 쪽에 따로 둔다
 *   (테스트도 계층 include 규칙을 지킨다: tests/state 는 state·messages·bus·common 만 볼 수 있다).
 */
#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "messages/packet.hpp"

namespace pi::state::test {

using msg::Json;

// (언어/문법 설명) 키가 없거나 null 이면 std::nullopt, 아니면 int 값을 담은 optional 을 돌려준다.
inline std::optional<int> opt_int(const Json& j, const char* key) {
    if (!j.contains(key) || j[key].is_null()) return std::nullopt;
    return j[key].get<int>();
}

inline msg::EntityRef entity_ref(const Json& j) {
    msg::EntityRef ref;
    // (언어/문법 설명) json::value(키, 기본값) 은 키가 없을 때 기본값을 돌려준다. 0u 는 unsigned 리터럴이라 반환 타입이 unsigned 가 된다.
    ref.entity_id = j.value("entity_id", 0u);
    ref.x = opt_int(j, "x_candidate");
    ref.y = opt_int(j, "y_candidate");
    ref.type_raw = opt_int(j, "type_raw");
    ref.subtype_raw = opt_int(j, "subtype_raw");
    return ref;
}

inline std::vector<msg::EntityRef> entity_refs(const Json& j, const char* key) {
    std::vector<msg::EntityRef> out;
    // (언어/문법 설명) if·for 의 본문이 한 문장이면 중괄호를 생략할 수 있다(여기서는 for 전체가 if 의 본문).
    if (j.contains(key))
        for (const auto& item : j[key]) out.push_back(entity_ref(item));
    return out;
}

inline std::vector<int> ints(const Json& j, const char* key) {
    std::vector<int> out;
    if (j.contains(key))
        for (const auto& item : j[key]) out.push_back(item.get<int>());
    return out;
}

// (개발지식을 위한 설명) kind 문자열로 분기해 맞는 struct 를 만든다. return 값이 각기 다른 struct 여도 반환 타입 msg::Decoded(variant)로 암시적 변환된다.
inline msg::Decoded decoded_from_json(const Json& d) {
    const std::string kind = d.value("kind", "");
    if (kind == "player_id_candidate") return msg::PlayerIdCandidate{d["entity_id"].get<std::uint32_t>()};
    if (kind == "character_selection_candidate") return msg::CharacterSelectionCandidate{};
    if (kind == "secondary_login_screen_candidate") return msg::SecondaryLoginScreenCandidate{};
    if (kind == "secondary_login_transition_candidate") return msg::SecondaryLoginTransitionCandidate{};
    if (kind == "game_entry_candidate") return msg::GameEntryCandidate{};
    if (kind == "map_transition_candidate") {
        msg::MapTransitionCandidate m;
        if (d.contains("map_name_candidate")) m.map_name = d["map_name_candidate"].get<std::string>();
        if (d.contains("entry_entity_id")) m.entry_entity_id = d["entry_entity_id"].get<std::uint32_t>();
        m.x = opt_int(d, "x_candidate");
        m.y = opt_int(d, "y_candidate");
        m.embedded_entities = entity_refs(d, "embedded_entities");
        m.compact_entities = entity_refs(d, "compact_entities");
        return m;
    }
    if (kind == "entity_position_updates") return msg::EntityPositionUpdates{entity_refs(d, "updates")};
    if (kind == "entity_detail_candidate") return msg::EntityDetailCandidate{entity_ref(d)};
    if (kind == "entity_container_candidate")
        return msg::EntityContainerCandidate{entity_refs(d, "embedded_entities"), entity_refs(d, "compact_entities")};
    if (kind == "entity_name_or_metadata") {
        msg::EntityNameOrMetadata n;
        n.id_u32 = d["id_u32_candidate"].get<std::uint32_t>();
        n.name = d.value("name_cp949", "");
        if (d.contains("player_id_by_name")) n.player_id_by_name = d["player_id_by_name"].get<std::uint32_t>();
        return n;
    }
    if (kind == "entity_update_candidate") return msg::EntityUpdateCandidate{d["entity_id"].get<std::uint32_t>()};
    if (kind == "entity_id_candidate")
        return msg::EntityIdCandidate{d["id_u32"].get<std::uint32_t>(), d["id_low16"].get<std::uint16_t>()};
    if (kind == "battle_wait_signal_candidate")
        return msg::BattleWaitSignalCandidate{d["entity_id"].get<std::uint32_t>()};
    if (kind == "battle_roster_candidate")
        return msg::BattleRosterCandidate{d["entity_id"].get<std::uint32_t>(), ints(d, "types_raw")};
    if (kind == "battle_participants_candidate") return msg::BattleParticipantsCandidate{ints(d, "types_raw")};
    if (kind == "battle_entry_candidate") return msg::BattleEntryCandidate{opt_int(d, "battle_marker"), ints(d, "types_raw")};
    if (kind == "battle_end_candidate")
        return msg::BattleEndCandidate{entity_refs(d, "embedded_entities"), entity_refs(d, "compact_entities")};
    if (kind == "battle_end_notice_candidate")
        return msg::BattleEndNoticeCandidate{entity_refs(d, "embedded_entities"), entity_refs(d, "compact_entities")};
    if (kind == "battle_result_snapshot_candidate") {
        msg::BattleResultSnapshotCandidate r;
        if (d.contains("experience_total") && !d["experience_total"].is_null())
            r.experience_total = d["experience_total"].get<std::int64_t>();
        r.experience_slots = ints(d, "experience_slots");
        if (d.contains("experience_gains"))
            for (const auto& g : d["experience_gains"]) r.experience_gains.push_back(g.get<std::int64_t>());
        r.embedded_entities = entity_refs(d, "embedded_entities");
        r.compact_entities = entity_refs(d, "compact_entities");
        return r;
    }
    if (kind == "satiety_candidate") return msg::SatietyCandidate{opt_int(d, "current")};
    if (kind == "combat_mode") return msg::CombatMode{d["entity_id"].get<std::uint32_t>(), d["combat"].get<bool>()};
    if (kind == "battle_start_request_candidate") return msg::BattleStartRequestCandidate{};
    if (kind == "battle_rejection_notice_candidate")
        return msg::BattleRejectionNoticeCandidate{d["values_raw"][0].get<std::uint32_t>(),
                                                   d["values_raw"][1].get<std::uint32_t>()};
    if (kind == "battle_rejection_response") return msg::BattleRejectionResponse{d.value("code_raw", 0)};
    if (kind == "client_movement_candidate") return msg::ClientMovementCandidate{};
    return msg::OtherKind{};
}

// packet_from_json 은 Python 레코드 dict 하나를 PacketEvent 로 바꿉니다(capture 는 CaptureStarted 의 값).
inline msg::PacketEvent packet_from_json(const Json& record, std::uint64_t capture) {
    msg::PacketEvent event;
    auto& meta = event.meta;
    meta.capture = capture;
    meta.direction = record.value("direction", "S2C") == "C2S" ? msg::Direction::C2S : msg::Direction::S2C;
    meta.server_port = record.value("server_port", 0);
    meta.src = record.value("src", "");
    meta.sport = record.value("sport", 0);
    meta.dst = record.value("dst", "");
    meta.dport = record.value("dport", 0);
    meta.session = record.value("session", std::int64_t{0});
    meta.unix_s = record.value("unix_s", 0.0);
    meta.captured_mono = record.value("captured_monotonic", 0.0);
    if (record.contains("opcode") && record["opcode"].is_string())
        // (언어/문법 설명) std::stoul(문자열, nullptr, 16) 은 "0x061B" 같은 16진수 문자열을 unsigned long 으로 바꾼다.
        meta.opcode = static_cast<std::uint16_t>(std::stoul(record["opcode"].get<std::string>(), nullptr, 16));
    meta.status = record.value("status", "decoded");
    const Json decoded = record.contains("decoded") ? record["decoded"] : Json::object();
    event.kind = decoded.value("kind", "");
    event.decoded = decoded_from_json(decoded);
    event.fields = decoded;
    return event;
}

}  // namespace pi::state::test
