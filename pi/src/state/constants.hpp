// 상태 계층이 쓰는 상수입니다(Python packet_monitor_core.MONSTER_TYPE_CANDIDATES, world.py·state.py 의 모듈 상수).
// 상태 판정의 수치가 코드 곳곳에 흩어지지 않고, 원본 Python 상수와 한곳에서 대조할 수 있게 모읍니다.
#pragma once

#include "common/game_types.hpp"

namespace pi::state {

// 몬스터·유저 유형 판정은 판단 계층도 쓰므로 common/game_types.hpp 에 한 벌만 둔다.
using common::is_monster_type;
using common::is_user_type;
inline constexpr auto MONSTER_TYPE_CANDIDATES = common::kMonsterTypeCandidates;

// FIELD_TYPE_MEMORY_SECONDS 는 필드에서 확인한 몬스터 유형을 ID 별로 기억하는 시간(초)입니다.
// 전투에서 돌아온 뒤 위치만 받은 몬스터의 유형을 복원하되, 오래되면 서버가 ID 를 재사용했을 수 있어 버립니다.
inline constexpr double FIELD_TYPE_MEMORY_SECONDS = 30;

// REJECTION_NOTICE_SECONDS 는 C2S 0x30DE(전투 불가 알림) 값을 표시하는 시간(초)입니다.
// 패킷 하나로 끝나는 신호라 잠깐 보여 주고 지워야 오래된 값으로 오해하지 않습니다.
inline constexpr double REJECTION_NOTICE_SECONDS = 5;

// ENDED_DISPLAY_SECONDS 는 전투 종료 뒤 '전투종료' 표시를 유지하는 시간(초)입니다.
// Python finish_battle 이 time.monotonic() + 1 로 정한 값이고, 판단 계층이 이 동안 영상을 한 장 받는다.
inline constexpr double ENDED_DISPLAY_SECONDS = 1;

// DIRECT_WAIT_HOLD_SECONDS 는 0x0622 직접 전투 대기 신호의 최소 교전 유지 시간(초)입니다.
// 다른 전투에 묶인 몬스터를 잠깐 클릭에서 빼려고 쓰며, 원본 world.apply 의 hold_s=2 와 같습니다.
inline constexpr double DIRECT_WAIT_HOLD_SECONDS = 2;

// PAIRED_HOLD_SECONDS 는 유저-몬스터 연속 ID 신호의 교전 유지 시간(초)입니다.
// 관찰한 신호 유지 구간이 11초라 그동안 그 몬스터를 다른 전투에 묶인 것으로 봅니다(confirmed_battle_target 도 같은 값).
inline constexpr double PAIRED_HOLD_SECONDS = 11;

// PAIR_WINDOW_SECONDS 는 유저 ID 뒤에 몬스터 ID 가 와야 하는 최대 간격(초)입니다.
// 같은 묶음 안에서 연달아 온 두 ID 만 교전 짝으로 보려는 것이고 원본 값은 0.020 입니다.
inline constexpr double PAIR_WINDOW_SECONDS = 0.020;

// ROSTER_VALID_SECONDS 는 진입 패킷에 아군이 없을 때 대신 쓰는 로스터·상대 정보의 유효 시간(초)입니다.
// 오래전 대기의 로스터가 새 전투에 섞이지 않게 하려고 원본 battle_entry 처리의 15초를 그대로 둡니다.
inline constexpr double ROSTER_VALID_SECONDS = 15;

}  // namespace pi::state
