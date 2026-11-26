// 게임 엔티티 유형 코드 상수입니다.
// 상태 계층(유형 기억·전투 종료 추정)과 판단 계층(사냥 대상 선택)이 같은 기준을 써야 하는데 서로 include 할 수 없으므로 common 에 둡니다.
// 원본: legacy/packet_monitor_core.py MONSTER_TYPE_CANDIDATES, legacy/pi_app/world.py is_monster.
#pragma once

#include <array>
#include <optional>

namespace pi::common {

// kMonsterTypeCandidates 는 엔티티 레코드의 type 바이트 가운데 몬스터로 보는 값입니다.
// 22바이트 압축 엔티티 레코드를 다른 바이트열과 가르는 판정 기준이기도 해서 원본과 같은 값을 둡니다.
inline constexpr std::array<int, 5> kMonsterTypeCandidates{0x44, 0x48, 0x49, 0x4A, 0x4D};

// is_monster_type 은 유형 코드가 kMonsterTypeCandidates 에 드는지 봅니다(값이 없으면 false).
// Python 의 `code in MONSTER_TYPE_CANDIDATES` 가 None 에 대해 False 인 것과 같게 optional 을 받습니다.
inline constexpr bool is_monster_type(std::optional<int> code) {
    if (!code) return false;
    for (int candidate : kMonsterTypeCandidates)
        if (candidate == *code) return true;
    return false;
}

// is_user_type 은 유형 코드가 유저(캐릭터) 코드 0x42·0x43 인지 봅니다.
// Python world.is_monster 가 이 두 값만 몬스터가 아니라고 보므로(유형 미수신 None 은 몬스터) 반대 판정으로 둡니다.
inline constexpr bool is_user_type(std::optional<int> code) {
    return code && (*code == 0x42 || *code == 0x43);
}

}  // namespace pi::common
