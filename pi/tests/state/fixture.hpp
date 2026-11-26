// 테스트 전용: StateModel 하나를 버스에 붙이고 사건을 넣어 스냅숏·사건을 확인하는 도구입니다.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "bus/bus.hpp"
#include "messages/clock.hpp"
#include "messages/packet.hpp"
#include "messages/state.hpp"
#include "state/state_model.hpp"

namespace pi::state::test {

inline std::string kind_name(const msg::Decoded& decoded) {
    static const char* names[] = {
        "other", "player_id_candidate", "character_selection_candidate", "secondary_login_screen_candidate",
        "secondary_login_transition_candidate", "game_entry_candidate", "map_transition_candidate",
        "entity_position_updates", "entity_detail_candidate", "entity_container_candidate", "entity_name_or_metadata",
        "entity_update_candidate", "entity_id_candidate", "battle_wait_signal_candidate", "battle_roster_candidate",
        "battle_participants_candidate", "battle_entry_candidate", "battle_end_candidate", "battle_end_notice_candidate",
        "battle_result_snapshot_candidate", "satiety_candidate", "combat_mode", "battle_start_request_candidate",
        "battle_rejection_notice_candidate", "battle_rejection_response", "client_movement_candidate"};
    static_assert(std::size(names) == std::variant_size_v<msg::Decoded>);
    return names[decoded.index()];
}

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
        send(std::move(decoded), PacketOptions{.stamp = stamp, .session = session});
    }

    void c2s(msg::Decoded decoded, double stamp = 100, std::int64_t session = 1) {
        send(std::move(decoded), PacketOptions{.stamp = stamp, .session = session, .direction = msg::Direction::C2S});
    }

    void flag(msg::SetManualFlag::Flag which, std::optional<bool> value) {
        bus.publish(msg::SetManualFlag{which, value});
        bus.dispatch();
    }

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
