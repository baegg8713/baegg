// 필드 자동 우클릭 대상이 될 수 있는지 판정하는 공용 규칙입니다.
// 원본: legacy/pi_app/targeting.py(exclusion_reason), legacy/pi_app/world.py(is_monster, is_typed_monster, battle_exclusion_reason),
//       legacy/pi_app/hunting.py(monster_type). Hunter 와 객체 목록(entity_rows)이 같은 규칙을 쓰게 한 곳에 둔다.
// 시각 now 는 epoch 초(패킷 캡처 시각과 같은 시계)다.
#pragma once

#include <optional>
#include <string>

#include "messages/state.hpp"

namespace pi::decide {

// kMovementWindowSeconds 는 "최근 실제로 움직인 객체"로 인정하는 시간 창(초)입니다.
// 정지한 몬스터는 이미 다른 유저와 전투 중이거나 사라졌을 가능성이 커서 이 시간 안에 움직인 객체만 누른다.
inline constexpr double kMovementWindowSeconds = 0.5;

// MonsterType 은 몬스터 유형 서명 (type_code, subtype)입니다.
// 자동 우클릭이 처음 누른 몬스터와 같은 유형만 노리므로 유형 비교에 쓰는 한 가지 형태를 정해 둔다.
struct MonsterType {
    int type_code = 0;
    std::optional<int> subtype;
    bool operator==(const MonsterType&) const = default;
    // text 는 Python 튜플 표기("(68, 5)", 하위 유형이 없으면 "(68, None)")입니다.
    // 로그·사유 문구를 Python 판과 같게 하려고 둡니다.
    std::string text() const;
};

// is_monster 는 유형 코드가 유저 코드(0x42·0x43)가 아닌 객체를 몬스터로 봅니다(유형 미수신도 몬스터).
// 유저를 클릭 대상에서 빼는 가장 바깥 규칙이다.
bool is_monster(const msg::EntitySnapshot& entity);

// is_typed_monster 는 유형 코드가 알려진 몬스터 코드(0x44·0x48·0x49·0x4A·0x4D)인지 봅니다.
// 유형이 확인된 몬스터만 믿어야 하는 표시(객체 목록 분류)에 쓴다.
bool is_typed_monster(const msg::EntitySnapshot& entity);

// monster_type 은 몬스터의 유형 서명을 돌려주고, 유저이거나 유형을 모르면 비어 있습니다.
// 유형 기준 비교가 사냥과 객체 목록에서 같은 모양을 쓰게 한 곳에서 만든다.
std::optional<MonsterType> monster_type(const msg::EntitySnapshot& entity);

// battle_exclusion_reason 은 다른 전투에 묶인 것으로 보이는 몬스터의 제외 사유입니다(없으면 비어 있음).
// 교전 신호·직접 대기(2초)·연속 신호(11초) 중 하나라도 있으면 그 몬스터를 누르면 전투로 이어지지 않는 것으로 보여 뺀다.
std::optional<std::string> battle_exclusion_reason(const msg::StateSnapshot& world, const msg::EntitySnapshot& entity,
                                                   double now);

// exclusion_reason 은 객체를 자동 우클릭 후보에서 빼야 하는 이유입니다(후보면 비어 있음).
// 검사 순서: 내 캐릭터 → 유저 → 좌표 없음 → 전투/대기 신호 → 최근 0.5초 내 이동. 먼저 걸린 사유 하나만 돌려준다.
std::optional<std::string> exclusion_reason(const msg::StateSnapshot& world, const msg::EntitySnapshot& entity,
                                            double now);

}  // namespace pi::decide
