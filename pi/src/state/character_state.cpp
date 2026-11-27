/*
 * [파일 개요] src/state/character_state.cpp
 * (앱으로서 설명) 내 캐릭터 상태 머신의 구현입니다. apply() 는 한 패킷을 받을 때마다
 *   (1) C2S 알림 처리 → (2) 월드 반영 "전" 에 종료 신호 확인·필드 좌표 백업 → (3) GameState::apply → (4) 반영 "후" 상태와 비교해
 *   세션 변경·로그인 단계·전투 거절·전투 진입·전투모드·대기·종료 후 좌표·필드 확정을 정리합니다.
 *   반영 전후 비교가 필요해서 이 순서가 중요합니다(예: 결과 패킷에 이미 새 필드 객체가 들어 있으면 종료 처리를 먼저 해야 객체가 지워지지 않음).
 * (개발지식을 위한 설명) "전 상태 스냅숏 → 갱신 → 후 상태와 비교해 전이(transition) 감지" 는 상태 머신 구현의 정석 패턴입니다.
 *   w.battle && !was_battle 같은 "상승 엣지(rising edge)" 검출로 전투 진입 순간을 한 번만 잡습니다.
 */
// CharacterState 구현입니다(Python legacy/pi_app/state.py). 분기 순서와 조건은 원본과 같게 둔다.
#include "state/character_state.hpp"

#include "state/constants.hpp"

namespace pi::state {

namespace {

// is_battle_end 는 전투 종료로 보는 사건(Python BATTLE_END_KINDS: 0x308C, 0x32DF, 0x0FA4)인지 봅니다.
// 셋 중 어느 것이 먼저 오거나 중복으로 와도 같은 종료 처리를 하려고 한 곳에 묶습니다.
bool is_battle_end(const msg::Decoded& decoded) {
    return std::holds_alternative<msg::BattleEndCandidate>(decoded) ||
           std::holds_alternative<msg::BattleEndNoticeCandidate>(decoded) ||
           std::holds_alternative<msg::BattleResultSnapshotCandidate>(decoded);
}

// end_entities 는 종료 사건에 실린 embedded + compact 엔티티 목록입니다(Python fields.get(...) 덧셈).
// 결과 패킷이 내 필드 좌표를 담고 있을 수 있어 종료 처리 뒤 그 좌표를 반영하려고 꺼냅니다.
std::vector<msg::EntityRef> end_entities(const msg::Decoded& decoded) {
    std::vector<msg::EntityRef> all;
    // (언어/문법 설명) 제네릭 람다(auto 매개변수, C++14): 세 가지 사건 타입 모두 embedded/compact 멤버가 있어 하나의 람다로 처리한다(컴파일 시점 덕 타이핑)
    auto take = [&](const auto& event) {
        all.insert(all.end(), event.embedded_entities.begin(), event.embedded_entities.end());
        all.insert(all.end(), event.compact_entities.begin(), event.compact_entities.end());
    };
    if (auto* a = std::get_if<msg::BattleEndCandidate>(&decoded)) take(*a);
    else if (auto* b = std::get_if<msg::BattleEndNoticeCandidate>(&decoded)) take(*b);
    else if (auto* c = std::get_if<msg::BattleResultSnapshotCandidate>(&decoded)) take(*c);
    return all;
}

// owns 는 사건의 entity_id 가 본캐인지 봅니다(Python fields['entity_id'] & 0xFFFF == w.player).
// 전투모드·전투 대기 신호는 본캐 것만 반영해야 다른 유저의 신호로 단계가 바뀌지 않습니다.
bool owns(const GameState& world, std::uint32_t entity_id) {
    return world.player && (entity_id & 0xFFFF) == *world.player;
}

}  // namespace

// (앱으로서 설명) 종료 패킷을 놓쳐도 "필드 몬스터가 다시 보이면 전투가 끝난 것" 이라는 보조 판정. 종료 신호가 하나만 있을 때보다 견고하다
std::optional<std::uint16_t> CharacterState::field_return_signal(const msg::Decoded& decoded) const {
    const GameState& w = world;  // (언어/문법 설명) 긴 이름 대신 짧은 별칭 참조. 복사가 아니라 같은 객체를 가리킨다
    auto is_player = [&](std::uint16_t ident) { return w.player && ident == *w.player; };
    if (auto* u = std::get_if<msg::EntityPositionUpdates>(&decoded)) {
        for (const auto& update : u->updates) {
            const auto ident = static_cast<std::uint16_t>(update.entity_id & 0xFFFF);
            const Entity* prior = w.entities.find(ident);
            if (!is_player(ident) && ((ident & 0x8000) || (prior && is_typed_monster(*prior)))) return ident;
        }
    } else if (std::holds_alternative<msg::EntityDetailCandidate>(decoded) ||
               std::holds_alternative<msg::EntityContainerCandidate>(decoded)) {
        std::vector<msg::EntityRef> details;
        if (auto* d = std::get_if<msg::EntityDetailCandidate>(&decoded)) {
            details.push_back(d->entity);
        } else {
            const auto& c = std::get<msg::EntityContainerCandidate>(decoded);  // (언어/문법 설명) std::get<T>: 타입이 다르면 예외(bad_variant_access). 앞의 holds_alternative 검사로 안전함이 보장된다
            details = c.embedded_entities;
            details.insert(details.end(), c.compact_entities.begin(), c.compact_entities.end());
        }
        for (const auto& detail : details) {
            const auto ident = static_cast<std::uint16_t>(detail.entity_id & 0xFFFF);
            if (!is_player(ident) && is_monster_type(detail.type_raw)) return ident;
        }
    }
    return std::nullopt;
}

void CharacterState::finish_battle(double now_mono) {
    GameState& w = world;
    w.battle = false;
    w.waiting_since.reset();
    field_confirmed = true;
    battle_started_at.reset();
    battle_entered_monotonic.reset();
    if (in_battle_cycle) {  // (개발지식을 위한 설명) 한 주기에 한 번만 실행되게 하는 가드 플래그(멱등성). 종료 패킷이 세 종류라 중복으로 올 수 있다
        ended_until = now_mono + ENDED_DISPLAY_SECONDS;
        w.entities.clear();
        if (w.player && field_position) w.entities.assign(*w.player, *field_position);
        in_battle_cycle = false;
    }
}

std::optional<EndEvidence> CharacterState::apply(const msg::PacketEvent& event, double now_mono) {
    const auto& meta = event.meta;
    const auto& decoded = event.decoded;
    const bool client_8000 = meta.direction == msg::Direction::C2S && meta.server_port == 8000;
    // 클라이언트(C2S)의 전투 불가 알림 0x30DE: 부호 없는 32비트 LE 두 값을 잠깐 표시만 한다.
    if (auto* notice = std::get_if<msg::BattleRejectionNoticeCandidate>(&decoded); client_8000 && notice) {
        rejection_notice = std::make_pair(notice->first, notice->second);
        rejection_notice_until = now_mono + REJECTION_NOTICE_SECONDS;
        return std::nullopt;
    }
    // 필드에서 내가 보낸 전투 시작 요청은 전투 주기의 시작으로 본다(서버 응답 전이라도 대기로 표시).
    if (client_8000 && world.session == meta.session &&
        std::holds_alternative<msg::BattleStartRequestCandidate>(decoded) && field_confirmed && !world.battle) {
        world.waiting_since = meta.unix_s;
        in_battle_cycle = true;
        ended_until = 0;
    }
    // 이하 상태는 게임 서버(8000)가 보낸 패킷으로만 바꾼다.
    if (meta.direction != msg::Direction::S2C || meta.server_port != 8000) return std::nullopt;

    GameState& w = world;
    const double stamp = meta.unix_s;
    const auto old_session = w.session;
    const auto old_player = w.player;
    const Entity* own_before = w.player ? w.entities.find(*w.player) : nullptr;  // (언어/문법 설명) 포인터는 w.apply 뒤 무효화될 수 있어 반영 전에만 쓴다(값이 필요하면 *own_before 로 복사)
    const bool was_battle = w.battle;
    std::optional<EndEvidence> end_evidence;
    if (field_confirmed && !w.battle && !w.waiting_since && own_before && own_before->x) field_position = *own_before;
    // 같은 세션의 전투 중, 전투 시작 뒤이고 순서가 뒤바뀌지 않은 패킷에서 필드 몬스터가 보이면 종료로 본다.
    const bool same_session = old_session == meta.session;
    if (was_battle && same_session && battle_started_at && stamp > *battle_started_at && stamp >= last_packet) {
        if (auto field_entity = field_return_signal(decoded)) {
            end_evidence = EndEvidence{event.kind, meta.opcode, field_entity};
            // 첫 필드 패킷을 반영하기 전에 필드 상태를 복원해야 그 패킷의 좌표가 남고 컨테이너 패킷이 객체를 채울 수 있다.
            finish_battle(now_mono);
            w.opponents.clear();
            w.opponent_entries.reset();
            w.pending_roster.clear();
        }
    }
    const bool battle_end = is_battle_end(decoded);
    if (battle_end && same_session && (was_battle || in_battle_cycle)) {
        end_evidence = EndEvidence{event.kind, meta.opcode, std::nullopt};
        // 결과 패킷이 첫 종료 신호이면서 이미 새 필드 객체를 담고 있을 수 있어, 월드 반영 전에 종료한다.
        finish_battle(now_mono);
    }
    w.apply(event);
    // 월드가 다른 세션의 패킷을 거부했으면(로그인 전환 신호가 아님) 캐릭터 상태도 바꾸지 않는다.
    // 원본은 이때 None 을 돌려준다(같은 세션이어야 근거가 생기므로 실제로 근거를 잃는 경우는 없다).
    if (w.session != meta.session) return std::nullopt;
    last_packet = stamp;
    connection_closed = false;
    peer = Peer{meta.src, meta.sport, meta.dst, meta.dport};
    if (old_player != w.player) combat.reset();
    const bool character_selection = std::holds_alternative<msg::CharacterSelectionCandidate>(decoded);
    const bool map_transition = std::holds_alternative<msg::MapTransitionCandidate>(decoded);
    // 새 세션·캐릭터 선택·맵 이동은 이전 캐릭터의 전투/필드 판단을 모두 무효로 만든다.
    if (old_session != w.session || character_selection || map_transition) {
        rejected = dead = checking_whisper = false;  // (언어/문법 설명) 연쇄 대입: 대입은 오른쪽부터 계산되고 값을 돌려주므로 셋 모두 false 가 된다
        ended_until = 0;
        login_step = "현재 접속 중";
        combat.reset();
        field_confirmed = false;
        field_position.reset();
        in_battle_cycle = false;
        battle_started_at.reset();
        battle_entered_monotonic.reset();
        battle_target.reset();
    }
    if (std::holds_alternative<msg::SecondaryLoginScreenCandidate>(decoded)) {
        login_step = "2차 로그인 화면";
    } else if (character_selection) {
        login_step = "캐릭터 선택 화면";
    } else if (std::holds_alternative<msg::SecondaryLoginTransitionCandidate>(decoded) ||
               std::holds_alternative<msg::GameEntryCandidate>(decoded)) {
        login_step = "현재 접속 중";
    }
    // 서버의 전투 거절(현재는 코드 14 로 확정된 응답): 대기를 풀고 필드로 돌아간 것으로 본다.
    if (std::holds_alternative<msg::BattleRejectionResponse>(decoded)) {
        rejected = true;
        w.waiting_since.reset();
        field_confirmed = field_position.has_value() || field_confirmed;
        in_battle_cycle = false;
    }
    // 월드가 막 전투로 바뀌었으면 새 전투 주기를 연다.
    if (w.battle && !was_battle) {
        battle_number++;
        battle_target = w.confirmed_battle_target(stamp);
        battle_started_at = stamp;
        // 퇴각 타이머는 캡처 시점(steady)부터 센다.
        battle_entered_monotonic = meta.captured_mono;
        rejected = false;
    }
    // 0x0619 전투모드는 본캐 것만 반영한다. 켜짐으로 바뀔 때 epoch 를 올려 판단 계층이 F 입력 시점을 안다.
    if (auto* mode = std::get_if<msg::CombatMode>(&decoded); mode && owns(w, mode->entity_id)) {
        if (mode->combat && combat != true) combat_epoch++;  // (언어/문법 설명) optional<bool> != true 는 "값 없음 또는 false" 일 때 참. 꺼짐→켜짐 전이에서만 세대를 올린다
        combat = mode->combat;
        if (mode->combat) rejected = false;
    }
    // 0x0622 전투 대기 신호가 본캐에 오면 전투 대기로 본다.
    if (auto* wait = std::get_if<msg::BattleWaitSignalCandidate>(&decoded); wait && owns(w, wait->entity_id)) {
        w.waiting_since = stamp;
        in_battle_cycle = true;
        field_confirmed = false;
    }
    if ((std::holds_alternative<msg::BattleEntryCandidate>(decoded) ||
         std::holds_alternative<msg::BattleRosterCandidate>(decoded)) &&
        (w.battle || w.waiting_since)) {
        field_confirmed = false;
        in_battle_cycle = true;
    }
    if (battle_end) {
        if (!end_evidence) finish_battle(now_mono);
        // 결과 패킷이 더 새로운 필드 위치를 담을 수 있다. 종료/결과 패킷이 중복으로 와도 새로 받은 필드 몬스터를 지우면 안 된다.
        if (w.player) {
            for (const auto& detail : end_entities(decoded)) {
                if ((detail.entity_id & 0xFFFF) == *w.player && detail.x && detail.y) {
                    w.position(*w.player, detail.x, detail.y, stamp);
                    break;
                }
            }
        }
    }
    const Entity* own = w.player ? w.entities.find(*w.player) : nullptr;
    // 이 패킷으로 내 좌표가 갱신됐으면(seen 이 이 패킷 시각) 일반 필드에 있다고 확정한다.
    if (std::holds_alternative<msg::EntityPositionUpdates>(decoded) ||
        std::holds_alternative<msg::EntityDetailCandidate>(decoded) ||
        std::holds_alternative<msg::EntityContainerCandidate>(decoded) || map_transition) {
        if (own && own->seen == stamp && own->x) field_confirmed = true;
    }
    if (field_confirmed && !w.battle && !w.waiting_since && own && own->x) field_position = *own;
    return end_evidence;
}

/*
 * (앱으로서 설명) 단계 판정 우선순위: 오프라인 > 사망 > 전투 > 전투 불가 사유 > 전투 대기 > 필드 미확정 > 전투모드 미수신 > 전투 가능/불가.
 *   표시 문구는 msg::phase_text 가 정하고, 판단 계층 status_view 가 이것으로 화면 단계를 정합니다.
 * (언어/문법 설명) 조기 반환(early return)의 연속. else 없이도 위의 return 이 아래를 막아 우선순위가 됩니다.
 */
msg::Phase CharacterState::phase() const {
    if (!capturing || connection_closed) return msg::Phase::Offline;
    if (dead) return msg::Phase::FieldBlocked;
    if (world.battle) return msg::Phase::Battle;
    if (!blocked_reason().empty()) return msg::Phase::FieldBlocked;
    if (world.waiting_since) return msg::Phase::Waiting;
    if (!field_confirmed) return msg::Phase::Unknown;
    if (!combat) return msg::Phase::FieldUnconfirmed;
    return *combat ? msg::Phase::FieldReady : msg::Phase::FieldBlocked;
}

std::string CharacterState::blocked_reason() const {
    if (dead) return "본캐릭터 사망";
    if (world.satiety == 0) return "포만감 0";
    if (rejected) return "전투 거부 패킷";
    return "";
}

}  // namespace pi::state
