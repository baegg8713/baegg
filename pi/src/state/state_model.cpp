/*
 * [파일 개요] src/state/state_model.cpp
 * (앱으로서 설명) StateModel 구현입니다. 이 파일의 관심사는 세 가지입니다.
 *   1) 거르기: 캡처 중이 아니거나 이전 캡처(capture_ 불일치)·다른 연결의 메시지는 버린다.
 *   2) 순서: 사건(BattleEnded 등)을 먼저 보내고 마지막에 StateChanged 를 보낸다. 판단 계층은 사건을 모아 두었다가 다음 스냅숏에서 처리한다.
 *   3) 변환: CharacterState → msg::StateSnapshot(make_snapshot). 엔티티마다 교전·대기 신호 시각을 함께 실어 판단 계층이 월드에 다시 묻지 않게 한다.
 * (개발지식을 위한 설명) "버스 연결부(얇은 껍데기) + 순수 로직(CharacterState)" 분리. 로직은 버스 없이 단위 테스트하고, 연결부는 메시지 순서만 책임진다.
 */
// StateModel 구현입니다. 상태 갱신 규칙은 CharacterState·GameState 에 있고, 여기서는 메시지 순서와 거르기만 정한다.
#include "state/state_model.hpp"

#include <string>
#include <utility>

namespace pi::state {

namespace {

// make_entity 는 엔티티 하나와 그 ID 에 걸린 교전·대기 신호를 스냅숏 한 칸으로 만듭니다.
// 판단 계층(targeting)이 월드에 다시 묻지 않고 클릭 제외 사유를 계산할 수 있게 신호 시각을 함께 싣습니다.
msg::EntitySnapshot make_entity(const GameState& world, std::uint16_t id, const Entity& entity) {
    msg::EntitySnapshot out;
    out.id = id;
    out.x = entity.x;
    out.y = entity.y;
    out.seen = entity.seen;
    out.moved_at = entity.moved_at;
    out.type_code = entity.type_code;
    out.subtype = entity.subtype;
    out.name = entity.name;
    // (언어/문법 설명) if 초기화문으로 찾은 반복자 it 의 범위를 이 if 문으로 한정한다. 같은 이름 it 를 아래 if 들에서 다시 쓸 수 있다
    if (auto it = world.engagements.find(id); it != world.engagements.end())
        out.engagement = msg::Engagement{it->second.actor, it->second.stamp, it->second.hold_s};
    if (auto it = world.wait_signals.find(id); it != world.wait_signals.end()) out.wait_signal_at = it->second;
    if (auto it = world.paired_wait_signals.find(id); it != world.paired_wait_signals.end())
        out.paired_signal_at = it->second;
    return out;
}

}  // namespace

/*
 * (앱으로서 설명) 상태 계층 내부 객체를 판단·UI 가 읽는 계약 타입(msg::StateSnapshot)으로 옮겨 담습니다. phase()·blocked_reason() 같은 파생 값도
 *   여기서 미리 계산해 실어, 받는 쪽이 같은 규칙을 다시 구현하지 않게 합니다.
 * (개발지식을 위한 설명) 내부 모델과 외부 계약(DTO)을 분리하면 내부 구현을 바꿔도 다른 계층이 영향을 받지 않습니다.
 *   엔티티는 order() 순서로 담아 Python dict 와 같은 순서를 보장합니다.
 */
msg::StateSnapshot make_snapshot(const CharacterState& state) {
    const GameState& w = state.world;
    msg::StateSnapshot s;
    s.capturing = state.capturing;
    s.connection_closed = state.connection_closed;
    s.session = w.session;
    s.server_ip = w.server_ip;
    if (state.peer)
        s.peer = state.peer->src + ":" + std::to_string(state.peer->sport) + ">" + state.peer->dst + ":" +
                 std::to_string(state.peer->dport);
    s.login_step = state.login_step;

    s.phase = state.phase();
    s.player = w.player;
    s.map_name = w.map_name;
    s.combat = state.combat;
    s.combat_epoch = state.combat_epoch;
    s.field_confirmed = state.field_confirmed;
    s.dead = state.dead;
    s.checking_whisper = state.checking_whisper;
    s.rejected = state.rejected;
    s.blocked_reason = state.blocked_reason();
    s.satiety = w.satiety;
    s.ended_until_mono = state.ended_until;
    if (state.rejection_notice) {
        s.rejection_notice_first = state.rejection_notice->first;
        s.rejection_notice_second = state.rejection_notice->second;
    }
    s.rejection_notice_until_mono = state.rejection_notice_until;

    s.battle = w.battle;
    s.waiting_since = w.waiting_since;
    s.battle_number = state.battle_number;
    s.battle_started_at = state.battle_started_at;
    s.battle_entered_mono = state.battle_entered_monotonic;
    if (state.battle_target)
        s.battle_target = msg::BattleTarget{state.battle_target->id, state.battle_target->type_code,
                                            state.battle_target->subtype};
    s.in_battle_cycle = state.in_battle_cycle;
    s.last_experience = w.last_experience;
    s.last_gains = w.last_gains;

    s.entities.reserve(w.entities.size());
    for (std::uint16_t id : w.entities.order()) s.entities.push_back(make_entity(w, id, *w.entities.find(id)));
    return s;
}

// (언어/문법 설명) 멤버 초기화 목록에서 state_ 를 쓰는 last_ 를 초기화한다. 멤버는 "선언 순서" 로 초기화되므로 헤더에서 state_ 가 last_ 보다 먼저 선언돼 있어야 안전하다
// (언어/문법 설명) std::make_shared<T>(...) 는 객체와 참조 계수 블록을 한 번에 할당하는 권장 생성 방법이다
StateModel::StateModel(bus::Bus& bus) : bus_(bus), last_(std::make_shared<const msg::StateSnapshot>(make_snapshot(state_))) {
    bus_.subscribe<msg::CaptureStarted>([this](const msg::CaptureStarted& m) { on_capture_started(m); });
    bus_.subscribe<msg::CaptureEnded>([this](const msg::CaptureEnded& m) { on_capture_ended(m); });
    bus_.subscribe<CaptureEndPending>([this](const CaptureEndPending& m) { on_capture_end_pending(m); });
    bus_.subscribe<msg::ConnectionClosed>([this](const msg::ConnectionClosed& m) { on_connection_closed(m); });
    bus_.subscribe<msg::PacketEvent>([this](const msg::PacketEvent& m) { on_packet(m); });
    bus_.subscribe<msg::Tick>([this](const msg::Tick& m) { on_tick(m); });
    bus_.subscribe<msg::SetManualFlag>([this](const msg::SetManualFlag& m) { on_manual_flag(m); });
    bus_.subscribe<msg::AcknowledgeRejection>([this](const msg::AcknowledgeRejection& m) { on_acknowledge_rejection(m); });
}

void StateModel::publish_snapshot(const msg::StateCause& cause) {
    auto snapshot = std::make_shared<msg::StateSnapshot>(make_snapshot(state_));  // (개발지식을 위한 설명) 만들 때만 non-const 로 필드를 채우고, last_(shared_ptr<const>) 에 넣는 순간부터 읽기 전용이 된다
    snapshot->version = ++version_;  // (언어/문법 설명) 전위 증가: 먼저 올리고 올린 값을 쓴다(첫 스냅숏 version 은 1)
    snapshot->capture_epoch = capture_epoch_;
    snapshot->cause = cause;
    last_ = snapshot;
    bus_.publish(msg::StateChanged{last_});
}

void StateModel::on_capture_started(const msg::CaptureStarted& message) {
    state_ = CharacterState{};  // (언어/문법 설명) 기본값으로 만든 임시 객체를 이동 대입해 상태를 통째로 초기화한다
    state_.capturing = true;
    capture_ = message.capture;
    capture_epoch_++;
    msg::StateCause cause;
    cause.source = msg::StateCause::Source::Capture;
    publish_snapshot(cause);
}

void StateModel::on_capture_ended(const msg::CaptureEnded& message) {
    if (message.capture != capture_) return;
    // 해석 계층이 이 CaptureEnded 앞의 패킷과 남은 조각을 사건으로 보내는 데 버스 한 바퀴가 걸린다.
    // 구독 순서(해석 계층이 먼저인지)에 기대지 않게 두 바퀴 미룬다.
    bus_.publish(CaptureEndPending{message.capture, 2});
}

void StateModel::on_capture_end_pending(const CaptureEndPending& pending) {
    if (pending.capture != capture_) return;
    if (pending.hops > 1) {
        bus_.publish(CaptureEndPending{pending.capture, pending.hops - 1});
        return;
    }
    state_.capturing = false;
    msg::StateCause cause;
    cause.source = msg::StateCause::Source::Capture;
    publish_snapshot(cause);
}

void StateModel::on_connection_closed(const msg::ConnectionClosed& message) {
    if (message.capture != capture_) return;
    // 지금 추적 중인 게임 연결이 닫힌 경우만 반영한다(다른 TCP 연결의 FIN/RST 는 무시).
    if (!state_.peer || !(*state_.peer == Peer{message.src, message.sport, message.dst, message.dport})) return;
    state_.connection_closed = true;
    msg::StateCause cause;
    cause.source = msg::StateCause::Source::Connection;
    cause.direction = msg::Direction::S2C;
    cause.server_port = message.sport;
    cause.dst = message.dst;
    publish_snapshot(cause);
}

/*
 * (앱으로서 설명) 패킷 사건 처리의 중심. 순서: (맵·캐릭터 변경이면) CharacterOrMapChanged → state_.apply → BattleEnded → BattleRejected
 *   → RejectionNoticeSeen → StateChanged. 판단 계층의 좌표 보정 기록 취소, 거절 14 처리(입력 중단·사진 저장), 전투 불가 영상 기록이 이 사건들로 시작됩니다.
 * (개발지식을 위한 설명) StateCause 에 "무엇 때문에 이 스냅숏이 생겼는지" 를 실어, 판단 계층이 패킷 사건을 따로 구독하지 않고도 원인을 알 수 있게 했습니다.
 */
void StateModel::on_packet(const msg::PacketEvent& event) {
    const auto& meta = event.meta;
    if (!state_.capturing || meta.capture != capture_) return;
    const bool server = meta.direction == msg::Direction::S2C;
    // 캐릭터·맵이 바뀌면 진행 중인 좌상단 보정 기록을 취소해야 하므로 상태 반영 전에 알린다.
    if (server && (std::holds_alternative<msg::MapTransitionCandidate>(event.decoded) ||
                   std::holds_alternative<msg::CharacterSelectionCandidate>(event.decoded) ||
                   std::holds_alternative<msg::PlayerIdCandidate>(event.decoded)))
        bus_.publish(msg::CharacterOrMapChanged{event.kind});

    const auto end_evidence = state_.apply(event, now_mono_);

    if (end_evidence)
        bus_.publish(msg::BattleEnded{end_evidence->source, end_evidence->opcode, end_evidence->field_entity,
                                      meta.unix_s, state_.battle_number});
    // 서버(8000)가 현재 세션에서 보낸 전투 거절. 코드별 대응(14 면 입력 중단)은 판단 계층이 정한다.
    if (auto* rejection = std::get_if<msg::BattleRejectionResponse>(&event.decoded);
        rejection && server && meta.server_port == 8000 && state_.world.session == meta.session)
        bus_.publish(msg::BattleRejected{rejection->code_raw, meta.unix_s, meta.captured_mono});
    // 클라이언트의 전투 불가 신호(C2S 0x30DE)는 판단 계층이 영상 기록을 시작하게 알린다.
    if (auto* notice = std::get_if<msg::BattleRejectionNoticeCandidate>(&event.decoded);
        notice && !server && meta.server_port == 8000)
        bus_.publish(msg::RejectionNoticeSeen{notice->first, notice->second, meta.unix_s});

    msg::StateCause cause;
    cause.source = msg::StateCause::Source::Packet;
    cause.direction = meta.direction;
    cause.server_port = meta.server_port;
    cause.kind = event.kind;
    cause.unix_s = meta.unix_s;
    cause.dst = meta.dst;
    publish_snapshot(cause);
}

void StateModel::on_tick(const msg::Tick& tick) { now_mono_ = tick.now_mono; }

void StateModel::on_manual_flag(const msg::SetManualFlag& message) {
    bool& flag = message.flag == msg::SetManualFlag::Flag::Dead ? state_.dead : state_.checking_whisper;  // (언어/문법 설명) 삼항 연산자의 두 결과가 같은 타입의 lvalue 라 참조로 받을 수 있다. 어느 멤버를 고칠지 고르는 관용구
    flag = message.value.value_or(!flag);  // (앱으로서 설명) 값이 없으면 토글(버튼 한 번에 켜기/끄기), 있으면 그 값으로 설정
    msg::StateCause cause;
    cause.source = msg::StateCause::Source::Flag;
    publish_snapshot(cause);
}

void StateModel::on_acknowledge_rejection(const msg::AcknowledgeRejection&) {
    state_.rejected = false;
    msg::StateCause cause;
    cause.source = msg::StateCause::Source::Command;
    publish_snapshot(cause);
}

}  // namespace pi::state
