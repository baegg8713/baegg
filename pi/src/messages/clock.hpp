/*
 * [파일 개요] src/messages/clock.hpp — 시간(Tick)과 종료(Shutdown) 메시지
 *
 * (앱으로서 설명)
 *   엔진 스레드(App::start 의 루프)가 10ms 마다 Tick 을 publish 한다. 상태·판단·영상 판독 계층은
 *   시계를 직접 읽지 않고 이 Tick 에 실린 시각만 "지금" 으로 쓴다. 사냥 간격(0.7~0.8초), 전투 16초 감시,
 *   영상 요청 간격 같은 모든 시간 판단이 이 값에서 출발한다.
 *   Shutdown 은 창 닫기·Ctrl+C·App::stop 때 한 번 퍼져, 각 계층이 입력 취소·진단 기록 닫기 등 정리를 하게 한다.
 *
 * (개발지식을 위한 설명)
 *   "시간을 주입한다(clock injection)" 는 테스트 가능성을 위한 대표 기법이다. 테스트는 실제로 16초를 기다리지 않고
 *   now_mono=16.0 인 Tick 을 publish 하면 된다. 같은 입력이면 같은 결과가 나와(결정적, deterministic) 재현이 쉽다.
 *   wall(달력 시각)과 mono(단조 증가 시각)를 구분하는 이유: wall 은 NTP 동기화로 뒤로 갈 수 있어 간격 계산에 쓰면 안 되고,
 *   mono 는 절대 뒤로 가지 않지만 날짜 의미가 없다. 그래서 로그·패킷 기록은 wall, 간격·마감은 mono 를 쓴다.
 *
 * (언어/문법 설명)
 *   struct 는 기본 접근이 public 인 class 다. 멤버에 "= 0" 처럼 기본값을 주면(기본 멤버 초기화자) Tick{} 만으로 모두 0 이 된다.
 */
// 시간 메시지입니다.
// 계층이 시계를 직접 읽지 않고 Tick 으로만 "지금"을 알게 해, 테스트가 시간을 메시지로 주입하고 재생(replay)이 같은 결과를 내게 합니다.
#pragma once

#include <cstdint>  // (언어/문법 설명) std::int64_t, std::uint64_t 처럼 비트 수가 고정된 정수 타입.

namespace pi::msg {

/*
 * (앱으로서 설명)
 *   App::make_tick 이 만들어 publish 한다(앱에서 시계를 읽는 유일한 곳). 받는 곳: StateModel(시간 경과 상태),
 *   DecisionEngine(사냥·전투·영상 정책 진행), FrameInterpreter(판독 끝 시각 기록).
 * (개발지식을 위한 설명)
 *   sequence 는 Tick 일련번호로, 몇 번째 Tick 인지 진단·테스트에서 구분할 때 쓴다.
 * (언어/문법 설명)
 *   double 초 단위: Python 원본(time.time())과 같은 단위라 골든 데이터 비교가 쉽다. 나노초는 정수(int64)로 따로 둔다.
 */
// Tick 은 엔진 루프가 주기마다 보내는 현재 시각입니다.
// 판단(사냥 간격·전투 와치독·보정 제한)은 입력이 없어도 시간이 지나면 진행해야 하므로 주기적인 신호가 필요합니다.
// 주기는 app 이 정한다(기본 10ms). 같은 Tick 안의 두 값은 같은 순간에 읽은 것이다.
struct Tick {
    double now_wall = 0;   // epoch 초 (Python time.time())
    double now_mono = 0;   // steady 초 (Python time.monotonic())
    std::int64_t now_wall_ns = 0;  // (앱으로서 설명) 나노초 epoch. 전투 불가 영상 기록 ID 등 정밀한 식별자로 쓴다.
    std::uint64_t sequence = 0;
};

/*
 * (앱으로서 설명) 보내는 곳: UI(창 닫기), App(시그널·stop). 받는 곳: 거의 모든 계층(ARCHITECTURE §5.1).
 * (언어/문법 설명) 멤버가 없는 빈 struct 도 "타입" 자체가 의미를 가진다. 버스는 타입으로 메시지를 구분하기 때문이다.
 */
// Shutdown 은 앱이 끝나기 직전에 한 번 보내는 메시지입니다.
// 진단 기록을 닫고 입력을 취소하는 등 계층마다 정리할 일을 버스로 알리기 위해 존재합니다.
struct Shutdown {};

}  // namespace pi::msg
