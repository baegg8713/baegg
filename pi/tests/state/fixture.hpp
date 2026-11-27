// 테스트 전용: StateModel 하나를 버스에 붙이고 사건을 넣어 스냅숏·사건을 확인하는 도구입니다.
/*
 * [파일 개요] tests/state/fixture.hpp
 * (앱으로서 설명) 상태 계층(StateModel) 테스트의 공용 준비 장치다. 패킷 사건(PacketEvent)·UI 수동 플래그·Tick 을 넣고
 *   나오는 StateChanged(스냅숏)·BattleEnded·BattleRejected 등을 Recorder 로 모은다.
 * (개발지식을 위한 설명) 해석 계층 없이 "이미 해석된 타입 있는 사건"을 직접 만들어 넣는다. 그래서 상태 규칙만 따로 검사할 수 있다.
 *   send·s2c·c2s 가 publish 와 dispatch 를 함께 해 주므로 테스트 본문은 "사건 → 확인" 으로 짧게 읽힌다.
 */
#pragma once  // (언어/문법 설명) 헤더 중복 포함 방지.

#include <cstdint>
#include <string>
#include <vector>

#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/packet.hpp"
#include "messages/state.hpp"
#include "state/state_model.hpp"

// (언어/문법 설명) C++17 중첩 이름공간 정의: namespace a::b::c { } 는 세 번 중첩한 것과 같다.
namespace pi::state::test {

// (개발지식을 위한 설명) kind_name 은 variant 의 대안 번호(index)를 해석 계층이 붙이는 kind 문자열로 바꾼다. 표 순서가 Decoded 정의 순서와 같아야 한다.
inline std::string kind_name(const msg::Decoded& decoded) {
    static const char* names[] = {
        "other", "player_id_candidate", "character_selection_candidate", "secondary_login_screen_candidate",
        "secondary_login_transition_candidate", "game_entry_candidate", "map_transition_candidate",
        "entity_position_updates", "entity_detail_candidate", "entity_container_candidate", "entity_name_or_metadata",
        "entity_update_candidate", "entity_id_candidate", "battle_wait_signal_candidate", "battle_roster_candidate",
        "battle_participants_candidate", "battle_entry_candidate", "battle_end_candidate", "battle_end_notice_candidate",
        "battle_result_snapshot_candidate", "satiety_candidate", "combat_mode", "battle_start_request_candidate",
        "battle_rejection_notice_candidate", "battle_rejection_response", "client_movement_candidate"};
    // (언어/문법 설명) static_assert 는 컴파일 시간 검사다. Decoded 에 대안을 더하고 표를 안 고치면 빌드가 실패해 실수를 바로 알려 준다.
    static_assert(std::size(names) == std::variant_size_v<msg::Decoded>);
    return names[decoded.index()];
}

// (개발지식을 위한 설명) 사건 메타데이터 기본값 묶음. 테스트는 바꿀 값만 지정한다(아래 지정 초기화 참고).
struct PacketOptions {
    double stamp = 100;
    std::int64_t session = 1;
    msg::Direction direction = msg::Direction::S2C;
    std::uint16_t port = 8000;
    double captured_mono = 0;
    std::optional<std::uint16_t> opcode{};
    std::string dst = "client";
};

inline msg::EntityRef ref(std::uint32_t id, std::optional<int> x, std::optional<int> y,
                          std::optional<int> type = std::nullopt, std::optional<int> subtype = std::nullopt) {
    return msg::EntityRef{id, x, y, type, subtype};
}

inline msg::EntityPositionUpdates moves(std::vector<msg::EntityRef> updates) {
    return msg::EntityPositionUpdates{std::move(updates)};
}

// (개발지식을 위한 설명) 멤버 선언 순서대로 생성된다: bus → model(상태 계층, bus 에 구독) → Recorder 들. 생성자에서 캡처를 시작해 둔다.
struct Fixture {
    bus::Bus bus;
    StateModel model{bus};
    bus::Recorder<msg::StateChanged> changes{bus};
    bus::Recorder<msg::BattleEnded> ended{bus};
    bus::Recorder<msg::BattleRejected> rejected{bus};
    bus::Recorder<msg::RejectionNoticeSeen> notices{bus};
    bus::Recorder<msg::CharacterOrMapChanged> character_changes{bus};
    std::uint64_t capture = 7;

    Fixture() { start(); }

    void start() {
        bus.publish(msg::CaptureStarted{capture, "eth0", ""});
        bus.dispatch();
    }

    // (앱으로서 설명) 상태 계층은 실제 시계를 읽지 않고 Tick 의 단조 시각만 쓴다. 테스트는 Tick 으로 시간을 원하는 만큼 "점프"시킨다.
    void mono(double now) {
        bus.publish(msg::Tick{now + 1e9, now, 0, 0});
        bus.dispatch();
    }

    msg::PacketEvent event(msg::Decoded decoded, PacketOptions o = {}) {
        msg::PacketEvent e;
        e.meta.capture = capture;
        e.meta.direction = o.direction;
        e.meta.server_port = o.port;
        const bool c2s = o.direction == msg::Direction::C2S;
        e.meta.src = c2s ? "client" : "server";
        e.meta.sport = c2s ? 50000 : o.port;
        e.meta.dst = c2s ? "server" : o.dst;
        e.meta.dport = c2s ? o.port : 50000;
        e.meta.session = o.session;
        e.meta.unix_s = o.stamp;
        e.meta.captured_mono = o.captured_mono;
        e.meta.opcode = o.opcode;
        e.meta.status = "decoded";
        e.kind = kind_name(decoded);
        e.decoded = std::move(decoded);
        return e;
    }

    void send(msg::Decoded decoded, PacketOptions o = {}) {
        bus.publish(event(std::move(decoded), o));
        bus.dispatch();
    }

    void s2c(msg::Decoded decoded, double stamp = 100, std::int64_t session = 1) {
        // (언어/문법 설명) C++20 지정 초기화(designated initializer): PacketOptions{.stamp = ..., .session = ...}. 선언 순서대로 적어야 한다.
        send(std::move(decoded), PacketOptions{.stamp = stamp, .session = session});
    }

    void c2s(msg::Decoded decoded, double stamp = 100, std::int64_t session = 1) {
        send(std::move(decoded), PacketOptions{.stamp = stamp, .session = session, .direction = msg::Direction::C2S});
    }

    void flag(msg::SetManualFlag::Flag which, std::optional<bool> value) {
        bus.publish(msg::SetManualFlag{which, value});
        bus.dispatch();
    }

    // (언어/문법 설명) model.snapshot() 은 shared_ptr<const StateSnapshot> 이라 * 로 역참조해 참조를 돌려준다.
    const msg::StateSnapshot& snap() const { return *model.snapshot(); }
    msg::Phase phase() const { return snap().phase; }
    const msg::EntitySnapshot* entity(std::uint16_t id) const { return snap().find(id); }

    // ready 는 Python 테스트 helper ready() 와 같이 FIELD_READY 상태를 만든다.
    void ready() {
        s2c(msg::PlayerIdCandidate{1});
        s2c(moves({ref(1, 10, 10)}));
        s2c(msg::CombatMode{1, true});
        s2c(msg::SatietyCandidate{2500});
    }
};

}  // namespace pi::state::test
