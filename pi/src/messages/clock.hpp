// 시간 메시지입니다.
// 계층이 시계를 직접 읽지 않고 Tick 으로만 "지금"을 알게 해, 테스트가 시간을 메시지로 주입하고 재생(replay)이 같은 결과를 내게 합니다.
#pragma once

#include <cstdint>

namespace pi::msg {

// Tick 은 엔진 루프가 주기마다 보내는 현재 시각입니다.
// 판단(사냥 간격·전투 와치독·보정 제한)은 입력이 없어도 시간이 지나면 진행해야 하므로 주기적인 신호가 필요합니다.
// 주기는 app 이 정한다(기본 10ms). 같은 Tick 안의 두 값은 같은 순간에 읽은 것이다.
struct Tick {
    double now_wall = 0;   // epoch 초 (Python time.time())
    double now_mono = 0;   // steady 초 (Python time.monotonic())
    std::int64_t now_wall_ns = 0;
    std::uint64_t sequence = 0;
};

// Shutdown 은 앱이 끝나기 직전에 한 번 보내는 메시지입니다.
// 진단 기록을 닫고 입력을 취소하는 등 계층마다 정리할 일을 버스로 알리기 위해 존재합니다.
struct Shutdown {};

}  // namespace pi::msg
