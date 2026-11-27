/*
 * [파일 개요] src/common/game_types.hpp — "몬스터인가, 유저인가" 를 가르는 게임 유형 코드
 *
 * (앱으로서 설명)
 *   패킷의 엔티티 레코드에는 type 바이트가 있고, 그 값으로 몬스터(0x44 등)와 유저 캐릭터(0x42·0x43)를 구분한다.
 *   자동 사냥(Hunter)은 몬스터만 우클릭해야 하고, 상태 계층은 전투 종료 판정 등에 이 구분을 쓴다.
 *
 * (개발지식을 위한 설명)
 *   두 계층이 같은 규칙을 써야 하는데 계층끼리 include 할 수 없으므로 공용 디렉터리 common/ 에 "한 벌만" 둔다(DRY, 단일 출처).
 *   값은 리버스 엔지니어링으로 관찰한 것이라 Python 원본과 똑같이 유지한다.
 *
 * (언어/문법 설명)
 *   inline constexpr 함수·변수: 컴파일 시간에 계산할 수 있고 헤더에 두어도 중복 정의가 되지 않는다.
 *   std::array<int, 5>: 크기가 타입에 들어간 고정 배열(스택에 놓이고 constexpr 가능).
 */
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
// (언어/문법 설명) std::optional<int> 를 값으로 받는다. if (!code) 는 "값이 없으면", *code 는 "들어 있는 값". 범위 for 로 배열을 돈다.
inline constexpr bool is_monster_type(std::optional<int> code) {
    if (!code) return false;
    for (int candidate : kMonsterTypeCandidates)
        if (candidate == *code) return true;
    return false;
}

// is_user_type 은 유형 코드가 유저(캐릭터) 코드 0x42·0x43 인지 봅니다.
// Python world.is_monster 가 이 두 값만 몬스터가 아니라고 보므로(유형 미수신 None 은 몬스터) 반대 판정으로 둡니다.
// (언어/문법 설명) code && (...) : optional 은 bool 로 변환되면 "값이 있는가" 이고, && 의 단락 평가로 값이 없으면 *code 를 읽지 않는다.
inline constexpr bool is_user_type(std::optional<int> code) {
    return code && (*code == 0x42 || *code == 0x43);
}

}  // namespace pi::common
