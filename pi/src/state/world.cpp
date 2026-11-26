// GameState 구현입니다(Python legacy/pi_app/world.py). 분기 순서와 조건은 원본과 같게 둔다.
#include "state/world.hpp"

#include <algorithm>

#include "state/constants.hpp"

namespace pi::state {

bool is_typed_monster(const Entity& entity) { return is_monster_type(entity.type_code); }

Entity& EntityTable::get_or_insert(std::uint16_t id) {
    auto [it, inserted] = entities_.try_emplace(id);
    if (inserted) order_.push_back(id);
    return it->second;
}

Entity* EntityTable::find(std::uint16_t id) {
    auto it = entities_.find(id);
    return it == entities_.end() ? nullptr : &it->second;
}

const Entity* EntityTable::find(std::uint16_t id) const {
    auto it = entities_.find(id);
    return it == entities_.end() ? nullptr : &it->second;
}

void EntityTable::assign(std::uint16_t id, const Entity& entity) { get_or_insert(id) = entity; }

void EntityTable::clear() {
    order_.clear();
    entities_.clear();
}

GameState::GameState() { reset_character(); }

void GameState::reset_character() {
    player.reset();
    map_name.clear();
    entities.clear();
    field_monster_types.clear();
    battle = false;
    waiting_since.reset();
    awaiting_result = false;
    marker.reset();
    allies.clear();
    opponents.clear();
    opponent_entries.reset();
    wait_signals.clear();
    paired_wait_signals.clear();
    engagements.clear();
    pending_wait_actor.reset();
    pending_roster.clear();
    roster_time = 0;
    satiety.reset();
    satiety_before.reset();
    satiety_after.reset();
    last_experience.reset();
    last_gains.clear();
}

Entity& GameState::position(std::uint32_t raw_ident, std::optional<int> x, std::optional<int> y, double stamp) {
    const auto ident = static_cast<std::uint16_t>(raw_ident & 0xFFFF);
    Entity& entity = entities.get_or_insert(ident);
    if (stamp < entity.seen) return entity;
    // 전투에서 돌아와 위치만 받은 객체는 30초 안에 같은 ID 로 확인한 유형을 복원한다.
    if (!entity.type_code && !battle) {
        auto known = field_monster_types.find(ident);
        if (known != field_monster_types.end()) {
            const double age = stamp - known->second.stamp;
            if (0 <= age && age <= FIELD_TYPE_MEMORY_SECONDS) {
                entity.type_code = known->second.type_code;
                entity.subtype = known->second.subtype;
            }
        }
    }
    // 최초 출현(좌표 없음)이나 같은 좌표 재수신은 이동이 아니다. Python 의 튜플 비교처럼 None 도 값으로 비교한다.
    const bool moved = entity.x && entity.y && (entity.x != x || entity.y != y);
    if (moved) {
        entity.moved_at = stamp;
        auto engaged = engagements.find(ident);
        // 다른 유저의 전투 종료는 해독된 이벤트가 없다. 관찰한 신호 유지 시간을 넘긴 뒤의 새 실제 이동이 있을 때만 교전 배제를 푼다.
        if (engaged != engagements.end() && stamp - engaged->second.stamp > engaged->second.hold_s)
            engagements.erase(engaged);
    }
    entity.x = x;
    entity.y = y;
    entity.seen = stamp;
    return entity;
}

void GameState::describe(const msg::EntityRef& detail, double stamp) {
    const auto ident = static_cast<std::uint16_t>(detail.entity_id & 0xFFFF);
    Entity& entity = position(ident, detail.x, detail.y, stamp);
    // position 이 오래된 패킷이라 무시했으면 유형도 덮어쓰지 않는다.
    if (stamp < entity.seen) return;
    const std::optional<int> code = detail.type_raw;
    const std::optional<int> subtype = detail.subtype_raw;
    // 하위 유형이 없는 상세는 같은 유형일 때 기존 하위 유형을 유지한다.
    if (subtype || entity.type_code != code) entity.subtype = subtype;
    entity.type_code = code;
    if (!battle) {
        if (is_typed_monster(entity) && subtype) {
            field_monster_types[ident] = FieldTypeMemory{*code, *subtype, stamp};
        } else if (!is_typed_monster(entity) || !entity.subtype) {
            field_monster_types.erase(ident);
        }
    }
}

std::optional<ConfirmedTarget> GameState::confirmed_battle_target(double stamp) const {
    if (!player) return std::nullopt;
    std::optional<std::uint16_t> found;
    int count = 0;
    for (const auto& [ident, paired_at] : paired_wait_signals) {
        const double age = stamp - paired_at;
        if (!(0 <= age && age <= PAIRED_HOLD_SECONDS)) continue;
        auto engaged = engagements.find(ident);
        if (engaged == engagements.end() || engaged->second.actor != player) continue;
        found = ident;
        count++;
    }
    if (count != 1) return std::nullopt;
    const Entity* entity = entities.find(*found);
    if (entity && entity->subtype && is_typed_monster(*entity))
        return ConfirmedTarget{*found, *entity->type_code, *entity->subtype};
    return std::nullopt;
}

namespace {

// is_login_transition 은 다른 세션의 패킷이라도 받아들이는 접속 전환 사건인지 봅니다.
// 이미 세션이 있을 때 이전 연결의 늦은 패킷을 버리되, 재접속·캐릭터 전환 신호로는 새 세션을 열어야 하기 때문입니다.
bool is_login_transition(const msg::Decoded& decoded) {
    return std::holds_alternative<msg::SecondaryLoginScreenCandidate>(decoded) ||
           std::holds_alternative<msg::CharacterSelectionCandidate>(decoded) ||
           std::holds_alternative<msg::GameEntryCandidate>(decoded) ||
           std::holds_alternative<msg::PlayerIdCandidate>(decoded);
}

// joined 는 embedded 뒤에 compact 를 이어 붙인 목록입니다(Python 의 리스트 덧셈).
// 맵 이동·컨테이너·결과 스냅샷이 두 목록을 같은 순서로 반영하므로 한곳에 둡니다.
std::vector<msg::EntityRef> joined(const std::vector<msg::EntityRef>& embedded,
                                   const std::vector<msg::EntityRef>& compact) {
    std::vector<msg::EntityRef> all;
    all.reserve(embedded.size() + compact.size());
    all.insert(all.end(), embedded.begin(), embedded.end());
    all.insert(all.end(), compact.begin(), compact.end());
    return all;
}

}  // namespace

void GameState::apply(const msg::PacketEvent& event) {
    const auto& meta = event.meta;
    const auto& decoded = event.decoded;
    if (meta.direction != msg::Direction::S2C || meta.server_port != 8000 || event.kind.empty()) return;
    const double stamp = meta.unix_s;
    if (session != meta.session) {
        // 이미 세션이 있으면 접속 전환 신호가 아닌 다른 세션 패킷은 버린다.
        if (session && !is_login_transition(decoded)) return;
        reset_character();
        session = meta.session;
        server_ip = meta.src;
    }
    // Python max(self.clock or stamp, stamp): 0 은 거짓이라 stamp 로 대신한다.
    clock = std::max((clock && *clock != 0) ? *clock : stamp, stamp);

    if (std::holds_alternative<msg::CharacterSelectionCandidate>(decoded)) {
        reset_character();
    } else if (auto* p = std::get_if<msg::PlayerIdCandidate>(&decoded)) {
        const auto id = static_cast<std::uint16_t>(p->entity_id);
        // 본캐가 바뀌면 이전 캐릭터 기준의 유형 기억을 버린다.
        if (player && *player != p->entity_id) field_monster_types.clear();
        player = id;
    } else if (auto* m = std::get_if<msg::MapTransitionCandidate>(&decoded)) {
        // 맵 이동은 객체 ID 공간이 바뀌므로 객체·신호·전투 상태를 모두 비운다.
        entities.clear();
        field_monster_types.clear();
        battle = false;
        waiting_since.reset();
        awaiting_result = false;
        opponents.clear();
        opponent_entries.reset();
        wait_signals.clear();
        paired_wait_signals.clear();
        engagements.clear();
        pending_wait_actor.reset();
        pending_roster.clear();
        map_name = m->map_name.value_or("");
        // Python fields.get("entry_entity_id", -1) & 0xFFFF: 없으면 0xFFFF 와 비교한다.
        const std::uint32_t entry = m->entry_entity_id.value_or(0xFFFFFFFFu) & 0xFFFF;
        // 원본은 x/y 가 없으면 KeyError 로 멈춘다. 여기서는 좌표가 있을 때만 반영한다.
        if (player && entry == *player && m->x && m->y) position(*player, m->x, m->y, stamp);
    } else if (auto* u = std::get_if<msg::EntityPositionUpdates>(&decoded)) {
        for (const auto& update : u->updates) position(update.entity_id, update.x, update.y, stamp);
    } else if (auto* d = std::get_if<msg::EntityDetailCandidate>(&decoded)) {
        describe(d->entity, stamp);
    } else if (auto* n = std::get_if<msg::EntityNameOrMetadata>(&decoded)) {
        entities.get_or_insert(static_cast<std::uint16_t>(n->id_u32 & 0xFFFF)).name = n->name;
        if (!player && n->player_id_by_name) player = static_cast<std::uint16_t>(*n->player_id_by_name);
    } else if (auto* e = std::get_if<msg::EntityUpdateCandidate>(&decoded)) {
        // 0x03FA 객체 갱신: 좌표를 무효화하고 그 ID 에 걸린 유형 기억·전투 신호를 모두 지운다.
        const auto ident = static_cast<std::uint16_t>(e->entity_id & 0xFFFF);
        field_monster_types.erase(ident);
        if (Entity* entity = entities.find(ident)) {
            entity->x.reset();
            entity->y.reset();
            entity->moved_at.reset();
            // 서버가 같은 ID 를 다른 하위 유형의 객체에 재사용할 수 있다.
            if (is_typed_monster(*entity)) {
                entity->type_code.reset();
                entity->subtype.reset();
            }
        }
        wait_signals.erase(ident);
        paired_wait_signals.erase(ident);
        engagements.erase(ident);
    } else if (auto* i = std::get_if<msg::EntityIdCandidate>(&decoded); i && (i->id_u32 >> 16) == 1) {
        // 필드는 짧은 묶음 안에서 유저 ID, 이어서 몬스터 ID 를 보낸다. 상위 16비트 1 인 ID 패킷만 이 신호로 본다.
        const std::uint16_t ident = i->id_low16;
        const Entity* entity = entities.find(ident);
        const bool actor_like =
            (player && ident == *player) || (entity && is_user_type(entity->type_code)) ||
            (0 < ident && ident < 0x8000 && (entity == nullptr || !entity->type_code || is_user_type(entity->type_code)));
        if (actor_like) {
            pending_wait_actor = std::make_pair(ident, stamp);
        } else if (((ident & 0x8000) || (entity && is_typed_monster(*entity))) && pending_wait_actor) {
            // 몬스터 ID 가 유저 ID 뒤 20ms 안에 오면 그 유저와 교전을 시작한 것으로 보고 11초 유지한다.
            auto [actor, seen] = *pending_wait_actor;
            pending_wait_actor.reset();
            const double gap = stamp - seen;
            if (actor != ident && 0 <= gap && gap <= PAIR_WINDOW_SECONDS) {
                paired_wait_signals[ident] = stamp;
                engagements[ident] = EngagementState{actor, stamp, PAIRED_HOLD_SECONDS};
            }
        }
    } else if (auto* w = std::get_if<msg::BattleWaitSignalCandidate>(&decoded)) {
        // 0x0622 직접 전투 대기 신호: 최소 2초 교전으로 기록하되 이미 아는 교전 유저와 더 긴 유지 시간은 보존한다.
        const auto ident = static_cast<std::uint16_t>(w->entity_id & 0xFFFF);
        wait_signals[ident] = stamp;
        EngagementState next{std::nullopt, stamp, DIRECT_WAIT_HOLD_SECONDS};
        auto previous = engagements.find(ident);
        if (previous != engagements.end()) {
            next.actor = previous->second.actor;
            next.hold_s = std::max(DIRECT_WAIT_HOLD_SECONDS, previous->second.hold_s);
        }
        engagements[ident] = next;
    } else if (auto* r = std::get_if<msg::BattleRosterCandidate>(&decoded)) {
        // 0x044D 본캐의 로스터(0 이 아닌 유형 코드)는 전투 대기 시작으로 본다. 진입 패킷에 아군이 없을 때 쓴다.
        if (!battle && (!player || (r->entity_id & 0xFFFF) == *player)) {
            pending_roster.clear();
            for (int code : r->types_raw)
                if (code) pending_roster.push_back(code);
            roster_time = stamp;
            waiting_since = stamp;
            opponents.clear();
            opponent_entries.reset();
        }
    } else if (auto* bp = std::get_if<msg::BattleParticipantsCandidate>(&decoded)) {
        if (waiting_since || battle) {
            opponent_entries = static_cast<int>(bp->types_raw.size());
            for (int code : bp->types_raw) opponents[code] = stamp;
        }
    } else if (auto* be = std::get_if<msg::BattleEntryCandidate>(&decoded)) {
        battle = true;
        waiting_since.reset();
        awaiting_result = true;
        marker = be->battle_marker;
        allies.clear();
        for (int code : be->types_raw)
            if (code) allies.push_back(code);
        // 진입 패킷에 아군 목록이 없으면 15초 안의 로스터로 대신하고, 15초 넘은 상대 정보는 버린다.
        if (allies.empty() && stamp - roster_time <= ROSTER_VALID_SECONDS) allies = pending_roster;
        std::erase_if(opponents, [&](const auto& item) { return !(stamp - item.second <= ROSTER_VALID_SECONDS); });
        satiety_before = satiety;
        satiety_after.reset();
    } else if (std::holds_alternative<msg::BattleEndCandidate>(decoded) ||
               std::holds_alternative<msg::BattleEndNoticeCandidate>(decoded)) {
        battle = false;
        waiting_since.reset();
    } else if (auto* s = std::get_if<msg::SatietyCandidate>(&decoded)) {
        satiety = s->current;
        if (awaiting_result) satiety_after = satiety;
    } else if (auto* rs = std::get_if<msg::BattleResultSnapshotCandidate>(&decoded)) {
        if (awaiting_result) {
            last_experience = rs->experience_total;
            last_gains.clear();
            const std::size_t n = std::min(rs->experience_slots.size(), rs->experience_gains.size());
            for (std::size_t k = 0; k < n; ++k) last_gains.emplace_back(rs->experience_slots[k], rs->experience_gains[k]);
        }
        battle = false;
        awaiting_result = false;
        waiting_since.reset();
        opponents.clear();
        opponent_entries.reset();
        pending_roster.clear();
    }

    // 필드에서 맵 이동·객체 컨테이너 패킷에 담긴 객체 상세를 모두 반영한다(전투 중 컨테이너는 전투 맵 객체라 건너뛴다).
    const auto* map_transition = std::get_if<msg::MapTransitionCandidate>(&decoded);
    const auto* container = std::get_if<msg::EntityContainerCandidate>(&decoded);
    const auto* result = std::get_if<msg::BattleResultSnapshotCandidate>(&decoded);
    if (!battle && (map_transition || container)) {
        const auto details = map_transition ? joined(map_transition->embedded_entities, map_transition->compact_entities)
                                            : joined(container->embedded_entities, container->compact_entities);
        for (const auto& detail : details) describe(detail, stamp);
    } else if (result && player) {
        // 결과 스냅샷은 본캐와 entity_id 상위 16비트가 같은 알려진 몬스터 유형만 반영한다(같은 맵 묶음으로 보인다).
        const auto& embedded = result->embedded_entities;
        auto own = std::find_if(embedded.begin(), embedded.end(),
                                [&](const msg::EntityRef& entry) { return (entry.entity_id & 0xFFFF) == *player; });
        if (own != embedded.end()) {
            const std::uint32_t group = own->entity_id >> 16;
            for (const auto& detail : joined(embedded, result->compact_entities))
                if ((detail.entity_id >> 16) == group && is_monster_type(detail.type_raw)) describe(detail, stamp);
        }
    }
}

}  // namespace pi::state
