// 자동 우클릭 대상 판정 구현입니다(targeting.hpp 설명 참고).
#include "decide/targeting.hpp"

#include "common/game_types.hpp"

namespace pi::decide {

std::string MonsterType::text() const {
    return "(" + std::to_string(type_code) + ", " + (subtype ? std::to_string(*subtype) : std::string("None")) + ")";
}

bool is_monster(const msg::EntitySnapshot& entity) { return !common::is_user_type(entity.type_code); }

bool is_typed_monster(const msg::EntitySnapshot& entity) { return common::is_monster_type(entity.type_code); }

std::optional<MonsterType> monster_type(const msg::EntitySnapshot& entity) {
    if (entity.type_code && is_monster(entity)) return MonsterType{*entity.type_code, entity.subtype};
    return std::nullopt;
}

std::optional<std::string> battle_exclusion_reason(const msg::StateSnapshot& world, const msg::EntitySnapshot& entity,
                                                   double now) {
    if (entity.engagement) {
        const auto& actor = entity.engagement->actor;
        const char* owner = actor && actor != world.player ? "다른 유저" : actor ? "자기 캐릭터" : "상대 미확인";
        return std::string(owner) + " 전투/대기 신호 · 클릭 제외";
    }
    if (entity.wait_signal_at && 0 <= now - *entity.wait_signal_at && now - *entity.wait_signal_at <= 2)
        return std::string("직접 전투 대기 신호 · 클릭 제외");
    if (entity.paired_signal_at && 0 <= now - *entity.paired_signal_at && now - *entity.paired_signal_at <= 11)
        return std::string("유저-몬스터 연속 신호 · 클릭 제외");
    return std::nullopt;
}

std::optional<std::string> exclusion_reason(const msg::StateSnapshot& world, const msg::EntitySnapshot& entity,
                                            double now) {
    if (world.player && entity.id == *world.player) return std::string("내 캐릭터");
    if (!is_monster(entity)) return std::string("유저");
    if (!entity.x || !entity.y) return std::string("좌표 없음");
    if (auto busy = battle_exclusion_reason(world, entity, now)) return busy;
    // 최초 출현·같은 좌표 재수신은 moved_at 을 바꾸지 않으므로 실제 좌표 변화만 "이동"으로 센다. 음수(미래 시각)도 제외한다.
    if (!entity.moved_at || !(0 <= now - *entity.moved_at && now - *entity.moved_at <= kMovementWindowSeconds))
        return std::string("최근 0.5초 내 실제 이동 없음");
    return std::nullopt;
}

}  // namespace pi::decide
