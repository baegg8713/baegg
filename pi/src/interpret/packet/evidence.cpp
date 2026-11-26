#include "evidence.hpp"

#include <algorithm>

#include "decode.hpp"

namespace pi::interpret::packet {

namespace {

// kMaxObjectKeys 는 PacketEvidence 가 기억하는 엔티티 키 수의 상한입니다.
// 오래 켜 둔 캡처에서 엔티티 표본이 끝없이 늘지 않게 하려는 메모리 상한이다(Python 과 같은 4096).
constexpr std::size_t kMaxObjectKeys = 4096;

// kMaxSamplesPerKey 는 엔티티 키 하나에 두는 본문 표본 수입니다.
// 같은 엔티티의 본문이 상태에 따라 조금씩 달라 최근 몇 개를 함께 비교하려고 둔다(Python 과 같은 4).
constexpr std::size_t kMaxSamplesPerKey = 4;

// as_string 은 바이트 조각을 키로 쓸 std::string 으로 복사합니다.
// 해시 표의 키와 표본 비교를 std::string 하나로 다루려고 둡니다.
std::string as_string(ByteView bytes) { return std::string(bytes.begin(), bytes.end()); }

// view_of 는 std::string 을 바이트 조각으로 봅니다.
// 표본 문자열을 본문과 비교할 때 복사하지 않으려고 둡니다.
ByteView view_of(const std::string& text) {
    return ByteView(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
}

// kind_of 는 decoded["kind"] 문자열을 돌려줍니다(없으면 빈 문자열).
// 모든 해석 결과에 kind 가 있지만, 테스트가 넣는 최소 dict 에서도 예외 없이 동작하게 합니다.
std::string kind_of(const Json& decoded) {
    auto it = decoded.find("kind");
    return it != decoded.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// match_at 은 body[offset:] 에서 22바이트 이상 레코드의 앞 10바이트를 EntityMatch 로 읽습니다.
// 내장·이웃 엔티티 레코드가 같은 머리(id u32, x u16, y u16, type u8, subtype u8)를 쓴다.
EntityMatch match_at(ByteView bytes, std::size_t record_start, std::size_t body_offset, std::size_t length) {
    EntityMatch entity;
    entity.body_offset = body_offset;
    entity.length = length;
    entity.entity_id = static_cast<std::uint32_t>(le_at(bytes, record_start, 4));
    entity.x = static_cast<std::uint16_t>(le_at(bytes, record_start + 4, 2));
    entity.y = static_cast<std::uint16_t>(le_at(bytes, record_start + 6, 2));
    entity.type_raw = bytes[record_start + 8];
    entity.subtype_raw = bytes[record_start + 9];
    return entity;
}

}  // namespace

Json to_json(const EntityMatch& entity) {
    return Json{{"body_offset", entity.body_offset}, {"length", entity.length}, {"entity_id", entity.entity_id},
                {"x_candidate", entity.x},           {"y_candidate", entity.y}, {"type_raw", entity.type_raw},
                {"subtype_raw", entity.subtype_raw}};
}

void PacketEvidence::observe_server(ByteView raw, Json& decoded, double stamp, std::optional<std::uint32_t> seq) {
    const std::string kind = kind_of(decoded);
    // raw[0:2] 길이, raw[2] 0, raw[3:7] opcode 다음이 본문이다.
    const ByteView body = sub(raw, 7);
    // 이벤트 후보는 바로 다음 메시지 하나에만 유효하므로 매 메시지마다 꺼내고 지운다.
    std::optional<EventCandidate> event = std::move(event_candidate_);
    event_candidate_.reset();
    if (kind == "field_event_packet_candidate" && last_battle_request_ && seq) {
        double elapsed = stamp - *last_battle_request_;
        if (elapsed >= 0 && elapsed <= 0.1) {
            double request_delay_ms = py_round1(elapsed * 1000);
            decoded["battle_request_delay_ms"] = request_delay_ms;
            decoded["battle_state"] = "event_pending";
            battle_state_ = "event_pending";
            // 다음 메시지가 바로 이어 붙었는지 보려고 이 메시지 끝의 seq(32비트로 감음)를 기억한다.
            event_candidate_ = EventCandidate{
                stamp, static_cast<std::uint32_t>((static_cast<std::uint64_t>(*seq) + raw.size()) & 0xFFFFFFFFULL),
                request_delay_ms, decoded.value("values_raw", Json::array())};
            last_battle_request_.reset();
        }
    } else if (kind == "short_battle_response" && decoded.value("code_raw", Json()) == 14 && event && seq &&
               *seq == event->end_seq && stamp - event->stamp >= 0 && stamp - event->stamp <= 0.1) {
        double response_delay_ms = py_round1((stamp - event->stamp) * 1000);
        decoded["kind"] = "battle_rejection_response";
        decoded["battle_state"] = "rejected";
        decoded["rejection_reason_candidate"] = "field_event_0x3239";
        decoded["event_opcode"] = "0x3239";
        decoded["event_values_raw"] = event->values_raw;
        decoded["battle_request_to_event_ms"] = event->request_delay_ms;
        decoded["event_to_response_ms"] = response_delay_ms;
        battle_state_ = "rejected";
        last_battle_rejection_ = Json{{"time", stamp},
                                     {"response_code", decoded["code_raw"]},
                                     {"event_values_raw", event->values_raw},
                                     {"battle_request_to_event_ms", event->request_delay_ms},
                                     {"event_to_response_ms", response_delay_ms}};
        battle_.reset();
        counting_attacks_ = false;
        last_battle_request_.reset();
    }
    // 캐릭터 선택 화면으로 돌아가면 이전 캐릭터의 엔티티·전투 기억은 쓸모가 없다.
    if (kind == "character_selection_candidate") {
        objects_.clear();
        order_.clear();
        roster_.reset();
        battle_.reset();
        attack_patterns_.clear();
        counting_attacks_ = false;
        last_battle_request_.reset();
    } else if (kind == "entity_detail_candidate" && body.size() >= 20) {
        // 앞 9바이트(id u32, x u16, y u16, type u8)를 키로, 같은 엔티티의 다른 본문 표본을 최근 순으로 4개까지 둔다.
        std::string key = as_string(sub(body, 0, 9));
        std::string sample = as_string(body);
        auto it = objects_.find(key);
        if (it == objects_.end()) {
            order_.push_back(key);
            it = objects_.emplace(key, std::make_pair(std::prev(order_.end()), std::vector<std::string>{})).first;
        } else {
            order_.splice(order_.end(), order_, it->second.first);
        }
        auto& samples = it->second.second;
        if (std::find(samples.begin(), samples.end(), sample) == samples.end()) {
            samples.insert(samples.begin(), sample);
            if (samples.size() > kMaxSamplesPerKey) {
                samples.resize(kMaxSamplesPerKey);
            }
        }
        // 메모리 상한: 엔티티 키를 넘으면 가장 오래 안 본 것부터 버린다.
        if (objects_.size() > kMaxObjectKeys) {
            objects_.erase(order_.front());
            order_.pop_front();
        }
    } else if (kind == "battle_roster_candidate") {
        roster_ = std::make_pair(stamp, as_string(sub(body, 2, 26)));
    } else if (kind == "battle_entry_candidate") {
        battle_ = std::make_pair(stamp, decoded["battle_marker"]);
        battle_state_ = "in_battle";
        decoded["battle_state"] = "in_battle";
        last_battle_request_.reset();
        attack_patterns_.clear();
        counting_attacks_ = true;
        // 20초 안의 0x044D 로스터와 진입 스냅샷의 슬롯 type 24바이트(body[62:86])가 같은지 기록한다.
        if (roster_ && stamp - roster_->first >= 0 && stamp - roster_->first <= 20) {
            decoded["roster_bytes_match"] = equals(sub(body, 62, 86), view_of(roster_->second));
        }
        roster_.reset();
    } else if (kind == "battle_end_candidate" || kind == "battle_end_notice_candidate" ||
               kind == "battle_result_snapshot_candidate") {
        if (kind != "battle_result_snapshot_candidate") {
            battle_state_ = "ended";
            decoded["battle_state"] = "ended";
        }
        if (!attack_patterns_.empty()) {
            decoded["estimated_kills"] = attack_patterns_.size();
        }
        counting_attacks_ = false;
        if (kind == "battle_result_snapshot_candidate") {
            attack_patterns_.clear();
        }
    }

    // 컨테이너·맵 전환·결과 스냅샷 안에 앞서 본 0x03F9 엔티티 본문이 그대로 들어 있는지 찾는다.
    if ((kind == "entity_container_candidate" || kind == "map_transition_candidate" ||
         kind == "battle_result_snapshot_candidate") &&
        !objects_.empty()) {
        std::vector<EntityMatch> embedded = find_embedded(body);
        if (!embedded.empty()) {
            Json list = Json::array();
            for (const auto& entity : embedded) {
                list.push_back(to_json(entity));
            }
            decoded["embedded_entities"] = std::move(list);
            if (kind == "map_transition_candidate" || kind == "battle_result_snapshot_candidate") {
                std::vector<EntityMatch> nearby = adjacent_compact_entities(body, embedded);
                if (!nearby.empty()) {
                    Json compact = Json::array();
                    for (const auto& entity : nearby) {
                        compact.push_back(to_json(entity));
                    }
                    decoded["compact_entities"] = std::move(compact);
                }
            }
        }
    }
    if (kind == "map_transition_candidate") {
        roster_.reset();
        battle_.reset();
        attack_patterns_.clear();
        counting_attacks_ = false;
    }
}

std::vector<EntityMatch> PacketEvidence::find_embedded(ByteView body) const {
    std::vector<EntityMatch> records;
    std::size_t offset = 0;
    while (offset + 20 <= body.size()) {
        auto it = objects_.find(as_string(sub(body, offset, offset + 9)));
        const std::string* match = nullptr;
        if (it != objects_.end()) {
            // 여러 표본이 맞으면 가장 긴 것(같은 길이면 먼저 나온 최신 표본)을 쓴다(Python max(key=len)).
            for (const std::string& sample : it->second.second) {
                if (starts_with(sub(body, offset), view_of(sample)) && (!match || sample.size() > match->size())) {
                    match = &sample;
                }
            }
        }
        if (!match) {
            offset += 1;
            continue;
        }
        records.push_back(match_at(view_of(*match), 0, offset, match->size()));
        offset += match->size();
    }
    return records;
}

std::vector<EntityMatch> PacketEvidence::adjacent_compact_entities(ByteView body,
                                                                    const std::vector<EntityMatch>& embedded) {
    std::map<std::int64_t, EntityMatch> records;
    std::vector<std::pair<std::int64_t, std::int64_t>> occupied;
    for (const auto& entry : embedded) {
        occupied.emplace_back(entry.body_offset, entry.body_offset + entry.length);
    }
    const std::int64_t n = static_cast<std::int64_t>(body.size());
    for (const auto& anchor : embedded) {
        std::uint32_t map_index = anchor.entity_id >> 16;
        const std::int64_t anchor_offset = static_cast<std::int64_t>(anchor.body_offset);
        const std::pair<std::int64_t, std::int64_t> directions[2] = {
            {-22, anchor_offset - 22}, {22, anchor_offset + static_cast<std::int64_t>(anchor.length)}};
        for (const auto& [step, start] : directions) {
            std::int64_t offset = start;
            while (offset >= 0 && offset <= n - 22) {
                // 이미 찾은 레코드 구간과 겹치면 그 방향 탐색을 멈춘다.
                bool overlaps = std::any_of(occupied.begin(), occupied.end(), [&](const auto& span) {
                    return offset < span.second && offset + 22 > span.first;
                });
                if (overlaps) {
                    break;
                }
                std::size_t at = static_cast<std::size_t>(offset);
                EntityMatch entity = match_at(body, at, at, 22);
                if (!entity.entity_id || (entity.entity_id >> 16) != map_index || !is_monster_type(entity.type_raw) ||
                    any_nonzero(sub(body, at + 15, at + 22))) {
                    break;
                }
                records[offset] = entity;
                offset += step;
            }
        }
    }
    std::vector<EntityMatch> ordered;
    for (const auto& [offset, entity] : records) {
        ordered.push_back(entity);
    }
    return ordered;
}

void PacketEvidence::observe_client(Json& decoded, double stamp) {
    if (kind_of(decoded) == "battle_start_request_candidate") {
        last_battle_request_ = stamp;
        battle_state_ = "pending";
        last_battle_rejection_.reset();
        decoded["battle_state"] = "pending";
    }
    if (counting_attacks_ && kind_of(decoded) == "client_battle_records_candidate") {
        std::size_t previous_count = attack_patterns_.size();
        bool found = false;
        for (const Json& record : decoded["records"]) {
            auto flag = record.find("attack_report_candidate");
            if (flag != record.end() && py_truthy(*flag)) {
                found = true;
                // 공격 보고 레코드의 words[4:8] 조합이 서로 다르면 다른 대상으로 보고, 그 가짓수를 처치 수 추정으로 쓴다.
                const Json& words = record["words_raw"];
                attack_patterns_.insert({words[4].get<std::uint32_t>(), words[5].get<std::uint32_t>(),
                                         words[6].get<std::uint32_t>(), words[7].get<std::uint32_t>()});
            }
        }
        if (found) {
            decoded["estimated_kills"] = attack_patterns_.size();
            decoded["estimated_kills_added"] = attack_patterns_.size() - previous_count;
        }
    }
    if (kind_of(decoded) == "battle_return_request_candidate" && battle_) {
        auto [entered, marker] = *battle_;
        // 진입 뒤 900초(15분) 안의 복귀 요청만 같은 전투로 본다.
        if (stamp - entered >= 0 && stamp - entered <= 900) {
            bool match = decoded["battle_marker"] == marker;
            decoded["battle_marker_match"] = match;
            if (match) {
                battle_.reset();
            }
        }
    }
}

void PlayerIdentity::observe(std::int64_t session, msg::Direction direction,
                             const std::pair<std::string, std::string>& peers, double stamp, Json& decoded) {
    const std::string kind = kind_of(decoded);
    if (direction == msg::Direction::S2C && kind == "character_selection_candidate") {
        names_.erase(session);
        auto it = entries_.find(peers);
        if (it != entries_.end()) {
            it->second.erase(session);
        }
    } else if (direction == msg::Direction::S2C && kind == "game_entry_candidate") {
        auto& entries = entries_[peers];
        // 5초보다 오래된 진입 기록은 이름과 이을 수 없으니 버린다.
        for (auto it = entries.begin(); it != entries.end();) {
            it = stamp - it->second > 5 ? entries.erase(it) : std::next(it);
        }
        entries[session] = stamp;
    } else if (direction == msg::Direction::C2S && kind == "aux_character_start_candidate") {
        auto it = entries_.find(peers);
        if (it == entries_.end()) {
            return;
        }
        std::vector<std::int64_t> recent;
        for (const auto& [key, seen] : it->second) {
            if (stamp - seen >= 0 && stamp - seen <= 5) {
                recent.push_back(key);
            }
        }
        const Json& name = decoded["name"];
        if (recent.size() == 1 && py_truthy(name)) {
            names_[recent[0]] = name.get<std::string>();
            it->second.erase(recent[0]);
        }
    } else if (direction == msg::Direction::S2C && kind == "entity_name_or_metadata") {
        auto it = names_.find(session);
        std::uint64_t ident = decoded["id_low16"].get<std::uint64_t>();
        // 0x8000 이상은 몬스터 등 비플레이어 객체 id 로 보여 제외한다.
        if (it != names_.end() && !it->second.empty() && decoded["name_cp949"] == it->second && ident > 0 &&
            ident < 0x8000) {
            decoded["player_id_by_name"] = ident;
        }
    }
}

void track_battle_experience(BattleExperience& active, std::int64_t session, Json& decoded) {
    const std::string kind = kind_of(decoded);
    if (kind == "battle_entry_candidate") {
        active.erase(session);
        if (decoded.contains("experience_by_slot")) {
            active[session] = {decoded["battle_marker"],
                               decoded["experience_by_slot"].get<std::vector<std::uint64_t>>(),
                               decoded["experience_slots"]};
        }
    } else if (kind == "battle_result_snapshot_candidate") {
        auto node = active.extract(session);
        if (node.empty() || !decoded.contains("experience_by_slot")) {
            return;
        }
        const auto& [marker, before, slots] = node.mapped();
        auto after = decoded["experience_by_slot"].get<std::vector<std::uint64_t>>();
        if (after.empty() || before.size() != after.size()) {
            return;
        }
        std::vector<std::int64_t> gains;
        bool decreased = false;
        __int128 total = 0;
        for (std::size_t i = 0; i < after.size(); ++i) {
            // 두 값 모두 2^63 미만(경험치를 2로 나눈 값)이라 차이는 int64 에 들어간다.
            std::int64_t gain = static_cast<std::int64_t>(after[i]) - static_cast<std::int64_t>(before[i]);
            gains.push_back(gain);
            decreased = decreased || gain < 0;
            total += gain;
        }
        if (decreased) {
            decoded["experience_comparison"] = "decrease_observed";
            return;
        }
        decoded["experience_gains"] = gains;
        // 합이 64비트를 넘는 일은 실제 경험치에서 생기지 않지만(Python 은 큰 정수), 넘으면 실수로 남긴다.
        if (total <= static_cast<__int128>(0xFFFFFFFFFFFFFFFFULL)) {
            decoded["experience_total"] = static_cast<std::uint64_t>(total);
        } else {
            decoded["experience_total"] = static_cast<double>(total);
        }
        decoded["experience_battle_marker"] = marker;
        decoded["experience_slots"] = slots;
    } else if (kind == "character_selection_candidate" || kind == "map_transition_candidate") {
        active.erase(session);
    }
}

}  // namespace pi::interpret::packet
